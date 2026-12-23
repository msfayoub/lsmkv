#include "lsmkv/sstable.hpp"

#include "lsmkv/bloom.hpp"
#include "lsmkv/coding.hpp"
#include "lsmkv/crc32c.hpp"

namespace lsmkv {
namespace {
constexpr uint64_t kMagic	   = 0x314c4254564b534cu; // "LSKVTBL1"
constexpr size_t   kFooterSize = 4 * 8 + 4 + 8;

uint32_t load32(std::string_view s, size_t off) {
	uint32_t v = 0;
	s.remove_prefix(off);
	get_fixed(&s, &v);
	return v;
}
} // namespace

// ---- Block ----

Status Block::parse(std::string data, std::shared_ptr<const Block>* out) {
	auto b	 = std::make_shared<Block>();
	b->data_ = std::move(data);
	if (b->data_.size() < 4)
		return Status::corruption("block too small");
	b->count_ = load32(b->data_, b->data_.size() - 4);
	if (b->count_ > (b->data_.size() - 4) / 4)
		return Status::corruption("bad block entry count");
	b->offsets_ = b->data_.size() - 4 - size_t{b->count_} * 4;
	Entry e;
	for (uint32_t i = 0; i < b->count_; ++i)
		if (!b->entry(i, &e))
			return Status::corruption("bad block entry");
	*out = std::move(b);
	return Status::ok();
}

bool Block::entry(uint32_t i, Entry* e) const {
	uint32_t off = load32(data_, offsets_ + size_t{i} * 4);
	if (off >= offsets_)
		return false;
	std::string_view in	  = std::string_view(data_).substr(off, offsets_ - off);
	uint32_t		 n	  = 0;
	uint64_t		 tag  = 0;
	if (!get_varint(&in, &n) || in.size() < n)
		return false;
	e->key = in.substr(0, n);
	in.remove_prefix(n);
	if (!get_fixed(&in, &tag) || (tag & 0xff) > 1 || !get_varint(&in, &n) || in.size() < n)
		return false;
	e->value = in.substr(0, n);
	e->seq	 = tag >> 8;
	e->type	 = static_cast<ValueType>(tag & 0xff);
	return true;
}

uint32_t Block::lower_bound(std::string_view key, uint64_t seq) const {
	uint32_t lo = 0, hi = count_;
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		Entry	 e;
		entry(mid, &e); // validated by parse()
		if (before(e.key, e.seq, key, seq))
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

// ---- TableBuilder ----

void TableBuilder::BlockData::add(std::string_view key, uint64_t seq, ValueType t, std::string_view v) {
	offsets.push_back(static_cast<uint32_t>(data.size()));
	put_varint(&data, static_cast<uint32_t>(key.size()));
	data.append(key);
	put_fixed<uint64_t>(&data, seq << 8 | static_cast<uint64_t>(t));
	put_varint(&data, static_cast<uint32_t>(v.size()));
	data.append(v);
}

std::string TableBuilder::BlockData::finish() {
	for (uint32_t o : offsets)
		put_fixed(&data, o);
	put_fixed(&data, static_cast<uint32_t>(offsets.size()));
	offsets.clear();
	return std::exchange(data, {});
}

Status TableBuilder::emit(std::string_view data, uint64_t* offset) {
	*offset = offset_;
	buffer_.append(data);
	put_fixed(&buffer_, crc32c(data));
	offset_ += data.size() + 4;
	if (buffer_.size() < (256 << 10))
		return Status::ok();
	Status s = file_.append(buffer_);
	buffer_.clear();
	return s;
}

Status TableBuilder::flush_block() {
	if (block_.offsets.empty())
		return Status::ok();
	std::string data   = block_.finish(), handle;
	uint64_t	offset = 0;
	Status		s	   = emit(data, &offset);
	put_fixed(&handle, offset);
	put_fixed<uint64_t>(&handle, data.size());
	index_.add(largest_, last_seq_, ValueType::kPut, handle);
	return s;
}

Status TableBuilder::add(std::string_view key, uint64_t seq, ValueType type, std::string_view value) {
	if (hashes_.empty())
		smallest_.assign(key);
	if (hashes_.empty() || largest_ != key) // one filter entry per key, not per version
		hashes_.push_back(bloom_hash(key));
	largest_.assign(key);
	last_seq_ = seq;
	block_.add(key, seq, type, value);
	return block_.data.size() >= block_bytes_ ? flush_block() : Status::ok();
}

Status TableBuilder::finish() {
	if (Status s = flush_block(); !s.is_ok())
		return s;
	const std::string filter = bloom_build(hashes_, bloom_bits_), index = index_.finish();
	uint64_t		  filter_off = 0, index_off = 0;
	if (Status s = emit(filter, &filter_off); !s.is_ok())
		return s;
	if (Status s = emit(index, &index_off); !s.is_ok())
		return s;
	std::string footer;
	put_fixed(&footer, filter_off);
	put_fixed<uint64_t>(&footer, filter.size());
	put_fixed(&footer, index_off);
	put_fixed<uint64_t>(&footer, index.size());
	put_fixed(&footer, crc32c(footer));
	put_fixed(&footer, kMagic);
	buffer_.append(footer);
	offset_ += footer.size();
	Status s = file_.append(buffer_);
	return s.is_ok() ? file_.sync() : s;
}

// ---- Table ----

Status Table::read_checked(uint64_t offset, uint64_t size, std::string* out) const {
	if (size > (uint64_t{1} << 33))
		return Status::corruption("bad block size");
	if (Status s = file_->read(offset, size + 4, out); !s.is_ok())
		return s;
	if (out->size() != size + 4 || crc32c(std::string_view(*out).substr(0, size)) != load32(*out, size))
		return Status::corruption("checksum mismatch in table " + std::to_string(number_));
	out->resize(size);
	return Status::ok();
}

Status Table::open(Env& env, const std::string& path, uint64_t number, uint64_t size,
				   BlockCache* cache, std::unique_ptr<Table>* out) {
	if (!env.file_exists(path))
		return Status::corruption("missing table " + path);
	auto t	   = std::make_unique<Table>();
	t->number_ = number;
	t->cache_  = cache;
	if (Status s = env.open_random(path, &t->file_); !s.is_ok())
		return s;

	std::string buf;
	if (size < kFooterSize)
		return Status::corruption("table too small: " + path);
	if (Status s = t->file_->read(size - kFooterSize, kFooterSize, &buf); !s.is_ok())
		return s;
	std::string_view in(buf);
	uint64_t		 filter_off = 0, filter_size = 0, index_off = 0, index_size = 0, magic = 0;
	uint32_t		 crc = 0;
	get_fixed(&in, &filter_off), get_fixed(&in, &filter_size);
	get_fixed(&in, &index_off), get_fixed(&in, &index_size);
	if (!get_fixed(&in, &crc) || !get_fixed(&in, &magic) || magic != kMagic ||
		crc32c(std::string_view(buf).substr(0, 32)) != crc)
		return Status::corruption("bad table footer: " + path);

	if (Status s = t->read_checked(filter_off, filter_size, &t->filter_); !s.is_ok())
		return s;
	std::string index;
	if (Status s = t->read_checked(index_off, index_size, &index); !s.is_ok())
		return s;
	if (Status s = Block::parse(std::move(index), &t->index_); !s.is_ok())
		return s;
	*out = std::move(t);
	return Status::ok();
}

Status Table::read_block(std::string_view handle, bool use_cache, std::shared_ptr<const Block>* b) const {
	uint64_t offset = 0, size = 0;
	if (!get_fixed(&handle, &offset) || !get_fixed(&handle, &size))
		return Status::corruption("bad block handle");
	use_cache = use_cache && cache_ != nullptr;
	if (use_cache && (*b = cache_->get(number_, offset)))
		return Status::ok();
	std::string data;
	if (Status s = read_checked(offset, size, &data); !s.is_ok())
		return s;
	if (Status s = Block::parse(std::move(data), b); !s.is_ok())
		return s;
	if (use_cache)
		cache_->insert(number_, offset, *b, (*b)->bytes());
	return Status::ok();
}

Status Table::get(std::string_view key, uint64_t snapshot, Lookup* result, std::string* value) const {
	*result = Lookup::kAbsent;
	if (!bloom_may_contain(filter_, key))
		return Status::ok();
	uint32_t i = index_->lower_bound(key, snapshot);
	if (i == index_->count())
		return Status::ok();
	Block::Entry e;
	index_->entry(i, &e);
	std::shared_ptr<const Block> b;
	if (Status s = read_block(e.value, true, &b); !s.is_ok())
		return s;
	uint32_t j = b->lower_bound(key, snapshot);
	if (j < b->count() && b->entry(j, &e) && e.key == key) {
		*result = e.type == ValueType::kPut ? Lookup::kFound : Lookup::kDeleted;
		value->assign(e.value);
	}
	return Status::ok();
}

class Table::Iter : public Iterator {
  public:
	Iter(const Table& t, bool use_cache) : t_(t), use_cache_(use_cache) {}
	bool valid() const override { return block_ != nullptr && status_.is_ok(); }
	void seek_to_first() override { load(0), settle(); }
	void seek(std::string_view k, uint64_t s) override {
		load(t_.index_->lower_bound(k, s));
		if (block_)
			pos_ = block_->lower_bound(k, s);
		settle();
	}
	void			 next() override { ++pos_, settle(); }
	std::string_view key() const override { return e_.key; }
	uint64_t		 seq() const override { return e_.seq; }
	ValueType		 type() const override { return e_.type; }
	std::string_view value() const override { return e_.value; }
	Status			 status() const override { return status_; }

  private:
	void load(uint32_t i) {
		index_pos_ = i;
		pos_	   = 0;
		block_.reset();
		if (i >= t_.index_->count())
			return;
		Block::Entry h;
		t_.index_->entry(i, &h);
		status_ = t_.read_block(h.value, use_cache_, &block_);
	}
	void settle() {
		while (valid() && pos_ >= block_->count())
			load(index_pos_ + 1);
		if (valid())
			block_->entry(pos_, &e_);
	}
	const Table&				 t_;
	bool						 use_cache_;
	std::shared_ptr<const Block> block_;
	uint32_t					 index_pos_ = 0, pos_ = 0;
	Block::Entry				 e_{};
	Status						 status_;
};

std::unique_ptr<Iterator> Table::iterator(bool use_cache) const {
	return std::make_unique<Iter>(*this, use_cache);
}

} // namespace lsmkv
