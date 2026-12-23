#include "lsmkv/btree/buffer_pool.hpp"

namespace lsmkv::btree {

BufferPool::BufferPool(RandomFile& file, LogManager& log, size_t frames)
	: file_(file), log_(log), frames_(std::max<size_t>(frames, 32)) {
}

Frame& BufferPool::victim() {
	// Two passes clear every reference bit; a third finds nothing only if all pages are pinned.
	for (size_t i = 0; i < 3 * frames_.size(); ++i) {
		Frame& f = frames_[hand_];
		hand_	 = (hand_ + 1) % frames_.size();
		if (!f.used)
			return f;
		if (f.pins > 0)
			continue;
		if (f.ref) {
			f.ref = false; // second chance
			continue;
		}
		if (f.dirty) {
			++stolen;
			write(f);
		}
		table_.erase(f.id);
		f.used = false;
		return f;
	}
	throw Failure{Status::io_error("all buffer pool pages are pinned")};
}

void BufferPool::write(Frame& f) {
	log_.flush(f.page().lsn());
	f.page().set_crc();
	check(file_.write(uint64_t{f.id} * kPageSize, {reinterpret_cast<const char*>(f.data.get()), kPageSize}));
	f.dirty	  = false;
	f.rec_lsn = 0;
}

Frame& BufferPool::fetch(PageId id, Mode mode) {
	if (auto it = table_.find(id); it != table_.end()) {
		++hits;
		Frame& f = frames_[it->second];
		f.ref	 = true;
		++f.pins;
		return f;
	}
	++misses;
	Frame& f = victim();
	if (!f.data)
		f.data = std::make_unique<uint8_t[]>(kPageSize);
	std::string buf;
	if (mode != Mode::kCreate)
		check(file_.read(uint64_t{id} * kPageSize, kPageSize, &buf));
	bool ok = buf.size() == kPageSize;
	if (ok) {
		std::memcpy(f.data.get(), buf.data(), kPageSize);
		ok = f.page().crc_ok();
	}
	if (!ok) {
		if (mode == Mode::kRead)
			throw Failure{Status::corruption("page " + std::to_string(id) + " is damaged")};
		std::memset(f.data.get(), 0, kPageSize);
	}
	f.id		= id;
	f.used		= true;
	f.dirty		= false;
	f.ref		= true;
	f.pins		= 1;
	f.rec_lsn	= 0;
	table_[id]	= static_cast<size_t>(&f - frames_.data());
	return f;
}

void BufferPool::write_older_than(Lsn lsn) {
	for (auto& f : frames_)
		if (f.used && f.dirty && f.rec_lsn < lsn)
			write(f);
}

std::vector<std::pair<PageId, Lsn>> BufferPool::dirty_pages() const {
	std::vector<std::pair<PageId, Lsn>> out;
	for (const auto& f : frames_)
		if (f.used && f.dirty)
			out.emplace_back(f.id, f.rec_lsn);
	return out;
}

} // namespace lsmkv::btree
