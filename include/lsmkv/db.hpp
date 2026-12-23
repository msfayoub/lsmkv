#pragma once
#include "lsmkv/kv_store.hpp"
#include "lsmkv/version.hpp"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

namespace lsmkv {

struct Options {
	size_t	 memtable_bytes = 4 << 20;
	size_t	 cache_bytes	= 8 << 20;
	size_t	 block_bytes	= 4096;
	size_t	 file_bytes		= 2 << 20;	// size at which compaction starts a new output file
	uint64_t level1_bytes	= 10 << 20; // each deeper level is 10 times larger
	int		 bloom_bits		= 10;
	size_t	 l0_compact		= 4;  // compact level 0 at this many files
	size_t	 l0_stop		= 12; // block writers at this many
	bool	 background		= true; // false: flush and compact inside write(), for repeatable tests
};

struct RecoveryInfo {
	uint64_t records	   = 0;
	uint64_t bytes_dropped = 0; // invalid WAL tail that was ignored
};

// Read view of one moment. Release it soon: compaction must keep every version it can see.
class Snapshot {
  public:
	uint64_t sequence() const { return seq_; }

  private:
	friend class DB;
	explicit Snapshot(uint64_t s) : seq_(s) {}
	uint64_t seq_;
};

// Log-structured merge tree. Thread-safe; readers never wait for flushes or compactions.
class DB : public KVStore {
  public:
	static Status open(const std::string& dir, std::unique_ptr<DB>* db, Env& env = posix_env(),
					   const Options& options = {});
	~DB() override;

	Status write(const WriteBatch& batch, WriteOptions o) override;
	Status get(std::string_view key, std::string* value) override { return get(key, value, nullptr); }
	Status scan(std::string_view lo, std::string_view hi, const ScanFn& fn) override {
		return scan(lo, hi, fn, nullptr);
	}
	Status get(std::string_view key, std::string* value, const Snapshot* snap);
	Status scan(std::string_view lo, std::string_view hi, const ScanFn& fn, const Snapshot* snap);

	// Must be released before the DB is destroyed.
	std::shared_ptr<const Snapshot> snapshot();

	Status flush();		// moves the memtable to level 0
	Status wait_idle(); // returns once no flush or compaction is needed

	uint64_t			last_sequence() const;
	const RecoveryInfo& recovery_info() const { return recovery_; }
	const BlockCache&	cache() const { return cache_; }
	std::vector<size_t> files_per_level() const;

  private:
	using Lock = std::unique_lock<std::mutex>;
	struct Writer {
		const WriteBatch*		batch; // null: force a memtable switch
		bool					sync;
		bool					done = false;
		Status					status;
		std::condition_variable cv;
	};
	struct Compaction {
		int					 level; // inputs[0] from level, inputs[1] from level + 1
		std::vector<FileRef> inputs[2];
	};
	struct ReadView {
		std::shared_ptr<MemTable>	   mem, imm;
		std::shared_ptr<const Version> version;
		uint64_t					   seq;
	};

	DB(std::string dir, Env& env, const Options& o)
		: dir_(std::move(dir)), env_(env), opt_(o), cache_(o.cache_bytes) {}
	std::string path(uint64_t number, const char* ext) const;
	ReadView	read_view(const Snapshot* snap) const;

	Status recover();
	Status submit(Writer& w);
	Status make_room(Lock& l, bool force);
	Status new_log(uint64_t number, std::unique_ptr<WritableFile>* f);
	Status build_table(const MemTable& mem, uint64_t number, FileRef* out);
	Status open_table(uint64_t number, uint64_t size, std::string lo, std::string hi, FileRef* out);

	// Background work. Only one thread runs these at a time.
	void					  background_loop();
	void					  run_pending(Lock& l);
	std::optional<Compaction> pick_compaction() const;
	Status					  flush_imm(Lock& l);
	Status					  compact(Lock& l, Compaction c);
	Status install(Lock& l, std::shared_ptr<Version> v, uint64_t log_number, uint64_t flushed_seq);

	const std::string dir_;
	Env&			  env_;
	const Options	  opt_;
	BlockCache		  cache_;
	RecoveryInfo	  recovery_;

	mutable std::mutex		  mu_; // protects everything below
	std::condition_variable	  work_cv_, done_cv_;
	std::unique_ptr<FileLock> lock_;
	std::deque<Writer*>		  writers_; // front = leader
	std::unique_ptr<WritableFile> wal_; // used by the leader only
	std::shared_ptr<MemTable> mem_, imm_;
	std::atomic<bool>		  has_imm_{false};
	uint64_t				  last_seq_ = 0;  // newest visible write
	uint64_t				  imm_seq_	= 0;  // last sequence number in imm_
	uint64_t				  wal_number_ = 0, next_file_ = 1;
	uint64_t				  log_number_ = 0, flushed_seq_ = 0; // as in the manifest
	std::shared_ptr<const Version> current_;
	std::multiset<uint64_t>	  snapshots_;
	std::array<std::string, Version::kLevels> compact_after_; // round-robin position per level
	bool					  busy_ = false, stop_ = false;
	Status					  error_; // sticky, see write()
	std::thread				  thread_;
};

} // namespace lsmkv
