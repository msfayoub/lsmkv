#pragma once
#include "lsmkv/env.hpp"

#include <map>
#include <mutex>
#include <random>

namespace lsmkv {

// In-memory disk that simulates power loss.
//
// Why not `kill -9`? Killing a process leaves the OS page cache intact, so data that was
// written but never fsynced still survives and a missing fsync goes unnoticed.
//
// At crash(), synced data survives. Each unsynced write may independently be kept, dropped
// (leaving a hole), torn at 512-byte sectors, or garbled. Each unsynced directory change may
// independently be kept or undone. This is at least as hostile as a journaling filesystem.
class FaultEnv : public Env {
  public:
	struct Inode {
		std::string									  live, durable;
		std::vector<std::pair<uint64_t, std::string>> pending; // unsynced writes, in order
	};

	Status create_dir(const std::string&) override { return Status::ok(); }
	Status list_dir(const std::string& path, std::vector<std::string>* names) override;
	bool   file_exists(const std::string& path) override;
	Status read_file(const std::string& path, std::string* out) override;
	Status create(const std::string& path, std::unique_ptr<WritableFile>* f) override;
	Status open_append(const std::string& path, std::unique_ptr<WritableFile>* f) override;
	Status open_random(const std::string& path, std::unique_ptr<RandomFile>* f) override;
	Status truncate(const std::string& path, uint64_t size) override;
	Status rename(const std::string& from, const std::string& to) override;
	Status remove(const std::string& path) override;
	Status sync_dir(const std::string& path) override;
	Status lock(const std::string&, std::unique_ptr<FileLock>*) override { return Status::ok(); }

	// Destroy any database using this env before calling crash(). Restores power.
	void crash(std::mt19937_64& rng);
	// After n more modifying operations, every further one fails until crash().
	void power_off_after(int64_t n);
	// Only the n-th next modifying operation fails (0 = the very next one).
	void fail_once(int64_t n);

  private:
	friend class FaultFile;
	Status charge(); // call with mu_ held, once per modifying operation

	std::mutex									  mu_;
	std::map<std::string, std::shared_ptr<Inode>> live_, durable_; // directory contents
	int64_t										  power_ = -1, once_ = -1;
};

} // namespace lsmkv
