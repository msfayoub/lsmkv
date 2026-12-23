#pragma once
#include "lsmkv/btree/buffer_pool.hpp"
#include "lsmkv/kv_store.hpp"

#include <map>
#include <mutex>
#include <optional>
#include <set>

namespace lsmkv {

struct BTreeOptions {
	size_t	 pool_pages		  = 4096;	   // 16 MiB
	uint64_t segment_bytes	  = 16 << 20;
	uint64_t checkpoint_bytes = 64 << 20; // log written between automatic checkpoints
};

struct AriesInfo {
	uint64_t analyzed = 0; // records read by the analysis pass
	uint64_t redone	  = 0; // page changes applied
	uint64_t skipped  = 0; // page changes already on disk
	uint64_t undone	  = 0; // operations rolled back
	uint64_t losers	  = 0; // transactions open at the crash
	uint64_t bytes_dropped = 0;
};

// B+ tree with a CLOCK buffer pool and ARIES recovery.
//
// Transactions lock each key they touch exclusively until they end (strict two-phase
// locking). A conflict returns busy at once instead of waiting, so there are no deadlocks.
// One mutex serializes all calls; transactions may still interleave.
class BTreeDB : public KVStore {
  public:
	using TxnId = uint64_t;
	using KVStore::del;
	using KVStore::put;

	static Status open(const std::string& dir, std::unique_ptr<BTreeDB>* db, Env& env = posix_env(),
					   const BTreeOptions& options = {});

	TxnId  begin();
	Status get(TxnId t, std::string_view key, std::string* value);
	Status put(TxnId t, std::string_view key, std::string_view value);
	Status del(TxnId t, std::string_view key);
	Status commit(TxnId t, WriteOptions o = {});
	Status abort(TxnId t);

	// Outside a transaction: write() is a transaction of its own; get() and scan() see only
	// committed data and return busy if an open transaction has uncommitted changes there.
	Status write(const WriteBatch& batch, WriteOptions o) override;
	Status get(std::string_view key, std::string* value) override;
	Status scan(std::string_view lo, std::string_view hi, const ScanFn& fn) override;

	Status			 checkpoint();
	const AriesInfo& recovery_info() const { return info_; }
	uint64_t		 stolen_pages() const { return pool_->stolen; }
	Status			 verify(); // checks the tree's structural invariants

  private:
	class PageSet;
	struct Txn {
		btree::Lsn			  first = 0, last = 0; // log records of this transaction
		std::set<std::string> keys;				   // locked
	};
	struct Undo; // how to reverse one operation
	enum class RecordType : uint8_t { kUpdate = 1, kClr, kCommit, kEnd, kCheckpoint };

	BTreeDB(std::string dir, Env& env, const BTreeOptions& o)
		: dir_(std::move(dir)), env_(env), opt_(o), log_(env, dir_, o.segment_bytes) {}

	template <typename F> Status guarded(F f); // locks, converts Failure to Status

	void recover();
	void redo(btree::Lsn lsn, std::string_view deltas, const std::map<btree::PageId, btree::Lsn>& dirty);
	void roll_back(std::map<TxnId, btree::Lsn> txns);
	void do_checkpoint();
	void end_txn(TxnId t);

	Status lock_key(TxnId t, std::string_view key);
	Status update(TxnId t, std::string_view key, const std::string_view* value);
	btree::Lsn log_change(RecordType type, TxnId t, btree::Lsn prev, std::string_view info, PageSet& pages);

	// Tree operations; both return the previous value.
	std::optional<std::string> tree_get(std::string_view key);
	std::optional<std::string> tree_put(PageSet& pages, std::string_view key, std::string_view value);
	std::optional<std::string> tree_del(PageSet& pages, std::string_view key);
	std::vector<btree::PageId> path_to(std::string_view key);
	void insert_into(PageSet& pages, std::vector<btree::PageId> path, std::string_view key, std::string_view value);

	const std::string						 dir_;
	Env&									 env_;
	const BTreeOptions						 opt_;
	std::mutex								 mu_;
	std::unique_ptr<FileLock>				 lock_;
	btree::LogManager						 log_;
	std::unique_ptr<RandomFile>				 file_;
	std::unique_ptr<btree::BufferPool>		 pool_;
	std::map<TxnId, Txn>					 txns_;
	std::map<std::string, TxnId, std::less<>> locks_;
	TxnId									 next_txn_	= 1;
	btree::Lsn								 last_checkpoint_ = 0;
	Status									 error_; // sticky: memory may no longer match the log
	AriesInfo								 info_;
};

} // namespace lsmkv
