#pragma once
#include "lsmkv/btree/log_manager.hpp"
#include "lsmkv/btree/page.hpp"

#include <unordered_map>

namespace lsmkv::btree {

struct Frame {
	PageId					   id	 = 0;
	bool					   used	 = false;
	bool					   dirty = false;
	bool					   ref	 = false; // CLOCK reference bit
	int						   pins	 = 0;
	Lsn						   rec_lsn = 0; // first record that dirtied the page since it was clean
	std::unique_ptr<uint8_t[]> data;

	Page page() { return Page(data.get()); }
};

// Page cache with CLOCK replacement and a steal / no-force policy: a dirty page may be
// written before its transaction commits (so recovery needs undo), and commit does not write
// pages (so recovery needs redo).
//
// WAL rule: the log is durable up to a page's LSN before the page is written.
// Not thread-safe; BTreeDB serializes access.
class BufferPool {
  public:
	enum class Mode {
		kRead,	  // a bad checksum is an error
		kCreate,  // new page: do not read, start with zeros
		kRecover, // a torn or missing page becomes zeros with LSN 0; redo rebuilds it
	};

	BufferPool(RandomFile& file, LogManager& log, size_t frames);

	Frame& fetch(PageId id, Mode mode = Mode::kRead); // pins the page
	void   unpin(Frame& f) { --f.pins; }

	void sync() { check(file_.sync()); }
	void write_older_than(Lsn lsn); // writes dirty pages with rec_lsn < lsn
	std::vector<std::pair<PageId, Lsn>> dirty_pages() const;

	uint64_t hits = 0, misses = 0, stolen = 0; // stolen: dirty pages written by eviction

  private:
	Frame& victim();
	void   write(Frame& f);

	RandomFile&						   file_;
	LogManager&						   log_;
	std::vector<Frame>				   frames_;
	std::unordered_map<PageId, size_t> table_;
	size_t							   hand_ = 0;
};

} // namespace lsmkv::btree
