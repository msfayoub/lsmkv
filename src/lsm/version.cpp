#include "lsmkv/version.hpp"

#include "lsmkv/coding.hpp"
#include "lsmkv/wal.hpp"

#include <algorithm>

namespace lsmkv {
namespace {
// First file whose largest key is >= key, in a sorted disjoint level.
size_t find_file(const std::vector<FileRef>& files, std::string_view key) {
	return static_cast<size_t>(std::lower_bound(files.begin(), files.end(), key,
												[](const FileRef& f, std::string_view k) { return f->largest < k; }) -
							   files.begin());
}
} // namespace

Status Version::get(std::string_view key, uint64_t snapshot, Lookup* r, std::string* value) const {
	*r = Lookup::kAbsent;
	// Data only moves down, so the first hit from the top is the newest version.
	for (const auto& f : levels[0]) {
		if (!f->overlaps(key, key))
			continue;
		Status s = f->table->get(key, snapshot, r, value);
		if (!s.is_ok() || *r != Lookup::kAbsent)
			return s;
	}
	for (size_t l = 1; l < kLevels; ++l) {
		size_t i = find_file(levels[l], key);
		if (i == levels[l].size() || levels[l][i]->smallest > key)
			continue;
		Status s = levels[l][i]->table->get(key, snapshot, r, value);
		if (!s.is_ok() || *r != Lookup::kAbsent)
			return s;
	}
	return Status::ok();
}

std::vector<FileRef> Version::overlapping(int level, std::string_view lo, std::string_view hi) const {
	std::vector<FileRef> out;
	for (const auto& f : levels[static_cast<size_t>(level)])
		if (f->overlaps(lo, hi))
			out.push_back(f);
	return out;
}

uint64_t Version::level_bytes(int level) const {
	uint64_t n = 0;
	for (const auto& f : levels[static_cast<size_t>(level)])
		n += f->size;
	return n;
}

void Version::add_iterators(std::vector<std::unique_ptr<Iterator>>* out) const {
	for (const auto& f : levels[0])
		out->push_back(f->table->iterator());
	for (size_t l = 1; l < kLevels; ++l)
		if (!levels[l].empty())
			out->push_back(level_iterator(levels[l], true));
}

namespace {
class LevelIter : public Iterator {
  public:
	LevelIter(std::vector<FileRef> files, bool c) : files_(std::move(files)), use_cache_(c) {}
	bool valid() const override { return it_ && it_->valid(); }
	void seek_to_first() override {
		if (open(0))
			it_->seek_to_first();
		settle();
	}
	void seek(std::string_view k, uint64_t s) override {
		if (open(find_file(files_, k)))
			it_->seek(k, s);
		settle();
	}
	void			 next() override { it_->next(), settle(); }
	std::string_view key() const override { return it_->key(); }
	uint64_t		 seq() const override { return it_->seq(); }
	ValueType		 type() const override { return it_->type(); }
	std::string_view value() const override { return it_->value(); }
	Status			 status() const override { return it_ ? it_->status() : Status::ok(); }

  private:
	bool open(size_t i) {
		pos_ = i;
		it_	 = i < files_.size() ? files_[i]->table->iterator(use_cache_) : nullptr;
		return it_ != nullptr;
	}
	void settle() { // on an error stay put, so that status() reports it
		while (it_ && !it_->valid() && it_->status().is_ok())
			if (open(pos_ + 1))
				it_->seek_to_first();
	}
	std::vector<FileRef>	  files_;
	bool					  use_cache_;
	size_t					  pos_ = 0;
	std::unique_ptr<Iterator> it_;
};

class MergingIter : public Iterator {
  public:
	explicit MergingIter(std::vector<std::unique_ptr<Iterator>> c) : children_(std::move(c)) {}
	bool valid() const override { return cur_ != nullptr; }
	void seek_to_first() override {
		for (auto& c : children_)
			c->seek_to_first();
		pick();
	}
	void seek(std::string_view k, uint64_t s) override {
		for (auto& c : children_)
			c->seek(k, s);
		pick();
	}
	void			 next() override { cur_->next(), pick(); }
	std::string_view key() const override { return cur_->key(); }
	uint64_t		 seq() const override { return cur_->seq(); }
	ValueType		 type() const override { return cur_->type(); }
	std::string_view value() const override { return cur_->value(); }
	Status			 status() const override { return status_; }

  private:
	// Linear scan: there are about ten children, too few for a heap to pay off.
	void pick() {
		cur_ = nullptr;
		for (auto& c : children_) {
			if (Status s = c->status(); !s.is_ok()) { // a failed child would hide its data
				status_ = s;
				cur_	= nullptr;
				return;
			}
			if (c->valid() && (!cur_ || before(c->key(), c->seq(), cur_->key(), cur_->seq())))
				cur_ = c.get();
		}
	}
	std::vector<std::unique_ptr<Iterator>> children_;
	Iterator*							   cur_ = nullptr;
	Status								   status_;
};
} // namespace

std::unique_ptr<Iterator> level_iterator(std::vector<FileRef> files, bool use_cache) {
	return std::make_unique<LevelIter>(std::move(files), use_cache);
}
std::unique_ptr<Iterator> merging_iterator(std::vector<std::unique_ptr<Iterator>> children) {
	return std::make_unique<MergingIter>(std::move(children));
}

std::string Manifest::encode() const {
	std::string p;
	put_fixed(&p, next_file), put_fixed(&p, log_number), put_fixed(&p, flushed_seq);
	put_fixed(&p, static_cast<uint32_t>(files.size()));
	for (const auto& f : files) {
		put_fixed(&p, f.level), put_fixed(&p, f.number), put_fixed(&p, f.size);
		put_string(&p, f.smallest), put_string(&p, f.largest);
	}
	return wal_encode(p);
}

Status Manifest::decode(std::string_view in, Manifest* m) {
	bool ok = false;
	wal_replay(in, [&](std::string_view p) {
		uint32_t n = 0;
		ok = get_fixed(&p, &m->next_file) && get_fixed(&p, &m->log_number) && get_fixed(&p, &m->flushed_seq) &&
			 get_fixed(&p, &n);
		for (uint32_t i = 0; ok && i < n; ++i) {
			File			 f{};
			std::string_view a, b;
			ok = get_fixed(&p, &f.level) && get_fixed(&p, &f.number) && get_fixed(&p, &f.size) &&
				 get_string(&p, &a) && get_string(&p, &b) && f.level < Version::kLevels;
			f.smallest.assign(a), f.largest.assign(b);
			m->files.push_back(std::move(f));
		}
		return false; // exactly one record
	});
	return ok ? Status::ok() : Status::corruption("bad manifest");
}

} // namespace lsmkv
