#pragma once
#include "lsmkv/env.hpp"

#include <functional>
#include <map>

namespace lsmkv::btree {

using Lsn = uint64_t; // byte position in the endless log; 0 means "none"

// The B+ tree engine reports internal failures by throwing this; BTreeDB turns it into a
// Status at its public API.
struct Failure {
	Status status;
};
inline void check(const Status& s) {
	if (!s.is_ok())
		throw Failure{s};
}

// Write-ahead log split into segment files named after their first LSN, so old segments can
// be deleted. Records use the WAL format (crc, length, payload); the payload starts with the
// record's own LSN, which rejects stale data.
class LogManager {
  public:
	LogManager(Env& env, std::string dir, uint64_t segment_bytes)
		: env_(env), dir_(std::move(dir)), segment_bytes_(segment_bytes) {}

	using RecordFn = std::function<void(Lsn, std::string_view)>;

	// Finds the segments, visits all valid records from `from` on, cuts off an invalid tail and
	// prepares for appending. Everything visited is durable afterwards.
	void open(Lsn from, const RecordFn& fn);
	void scan(Lsn from, const RecordFn& fn); // visits all records up to end()

	Lsn			append(std::string_view payload); // buffered
	void		write_out();					  // hands the buffer to the OS
	void		flush(Lsn upto);				  // makes the record at `upto` durable
	void		flush_all() { flush(end_ - 1); }
	std::string read(Lsn lsn); // payload of one record
	void		drop_before(Lsn lsn);
	Lsn			end() const { return end_; }
	uint64_t	bytes_dropped() const { return dropped_; }

  private:
	std::string path(Lsn start) const;
	void		start_segment(Lsn start);

	Env&						  env_;
	std::string					  dir_;
	uint64_t					  segment_bytes_;
	std::map<Lsn, std::unique_ptr<RandomFile>> segments_; // by first LSN
	std::unique_ptr<WritableFile> out_;					  // last segment
	std::string					  buffer_;
	Lsn							  end_ = 1, durable_ = 1; // next LSN; everything below durable_ is synced
	uint64_t					  dropped_ = 0;
};

} // namespace lsmkv::btree
