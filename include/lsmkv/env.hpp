#pragma once
#include "lsmkv/status.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lsmkv {

// Append-only file. append() alone promises nothing after a power failure; only bytes
// appended before a successful sync() are durable.
class WritableFile {
  public:
	virtual ~WritableFile()						= default;
	virtual Status append(std::string_view data) = 0;
	virtual Status sync()						= 0;
};

// Read/write file with positioned I/O. Same durability rule as WritableFile.
class RandomFile {
  public:
	virtual ~RandomFile() = default;
	// Reads up to n bytes; *out is shorter only at end of file.
	virtual Status read(uint64_t offset, size_t n, std::string* out) const = 0;
	virtual Status write(uint64_t offset, std::string_view data)		  = 0;
	virtual Status sync()												  = 0;
};

class FileLock {
  public:
	virtual ~FileLock() = default;
};

// Everything the engines do to the disk goes through here, so tests can substitute a disk
// that loses data (see FaultEnv).
class Env {
  public:
	virtual ~Env()																		 = default;
	virtual Status create_dir(const std::string& path)									 = 0; // ok if it exists
	virtual Status list_dir(const std::string& path, std::vector<std::string>* names)	 = 0;
	virtual bool   file_exists(const std::string& path)									 = 0;
	virtual Status read_file(const std::string& path, std::string* out)					 = 0;
	virtual Status create(const std::string& path, std::unique_ptr<WritableFile>* f)	 = 0; // empties it
	virtual Status open_append(const std::string& path, std::unique_ptr<WritableFile>* f) = 0;
	virtual Status open_random(const std::string& path, std::unique_ptr<RandomFile>* f)	 = 0;
	virtual Status truncate(const std::string& path, uint64_t size)						 = 0; // and sync
	virtual Status rename(const std::string& from, const std::string& to)				 = 0;
	virtual Status remove(const std::string& path)										 = 0;
	// fsync on a file does not persist its directory entry. Creations, renames and removals
	// are durable only after this.
	virtual Status sync_dir(const std::string& path)						 = 0;
	virtual Status lock(const std::string& path, std::unique_ptr<FileLock>* l) = 0;

	std::atomic<uint64_t> bytes_written{0};
	std::atomic<uint64_t> syncs{0};
};

Env& posix_env();

// Replaces dir/name so that a crash leaves either the old or the new content, never a mix.
Status atomic_write(Env& env, const std::string& dir, const std::string& name, std::string_view data);

} // namespace lsmkv
