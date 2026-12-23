#pragma once
#include "lsmkv/sstable.hpp"

#include <array>

namespace lsmkv {

// One SSTable on disk. Shared by all versions that contain it; once marked obsolete, the
// file is deleted when the last reader lets go of it.
struct TableFile {
	uint64_t			   number = 0, size = 0;
	std::string			   smallest, largest; // user keys, inclusive
	std::unique_ptr<Table> table;
	Env*				   env = nullptr;
	std::string			   path;
	std::atomic<bool>	   obsolete{false};

	~TableFile() {
		if (obsolete) {
			table.reset();
			(void)env->remove(path); // a leftover file is cleaned up at the next open
		}
	}
	bool overlaps(std::string_view lo, std::string_view hi) const { return largest >= lo && smallest <= hi; }
};
using FileRef = std::shared_ptr<TableFile>;

// Immutable set of files forming the tree. Readers hold a shared_ptr to the version they
// started with, so compaction never pulls files out from under them.
//
// Level 0: flushed memtables, newest first; key ranges may overlap.
// Level 1 and up: sorted by key; user-key ranges are disjoint within a level.
struct Version {
	static constexpr int						kLevels = 7;
	std::array<std::vector<FileRef>, kLevels> levels;

	Status				 get(std::string_view key, uint64_t snapshot, Lookup* r, std::string* value) const;
	std::vector<FileRef> overlapping(int level, std::string_view lo, std::string_view hi) const;
	uint64_t			 level_bytes(int level) const;
	void				 add_iterators(std::vector<std::unique_ptr<Iterator>>* out) const;
};

// Concatenation of disjoint, sorted files.
std::unique_ptr<Iterator> level_iterator(std::vector<FileRef> files, bool use_cache);
// Merges children into internal order.
std::unique_ptr<Iterator> merging_iterator(std::vector<std::unique_ptr<Iterator>> children);

// Durable description of a version; replaced atomically as one checksummed file.
struct Manifest {
	struct File {
		uint32_t	level;
		uint64_t	number, size;
		std::string smallest, largest;
	};
	uint64_t		  next_file = 1;
	uint64_t		  log_number = 0;  // logs below this one are already in SSTables
	uint64_t		  flushed_seq = 0; // sequence number at which log_number starts
	std::vector<File> files;

	std::string	  encode() const;
	static Status decode(std::string_view in, Manifest* m);
};

} // namespace lsmkv
