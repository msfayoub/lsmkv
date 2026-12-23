#pragma once
#include "lsmkv/env.hpp"
#include "lsmkv/write_batch.hpp"

#include <functional>

namespace lsmkv {

struct WriteOptions {
	// true:  when write() returns ok, the batch survives power loss.
	// false: faster; a crash may lose the most recent writes, but never reorders them.
	bool sync = false;
};

using ScanFn = std::function<bool(std::string_view key, std::string_view value)>;

// Interface shared by the LSM engine (DB) and the B+ tree engine (BTreeDB).
//
// Guarantee of both: after a crash, the state equals the result of applying some prefix of
// the committed write history, and that prefix includes every write acknowledged with
// sync = true. Batches are atomic.
class KVStore {
  public:
	virtual ~KVStore()													 = default;
	virtual Status write(const WriteBatch& batch, WriteOptions o)		 = 0;
	virtual Status get(std::string_view key, std::string* value)		 = 0;
	// Live pairs with lo <= key < hi in key order; fn returns false to stop early and must
	// not call back into the store.
	virtual Status scan(std::string_view lo, std::string_view hi, const ScanFn& fn) = 0;

	Status put(std::string_view key, std::string_view value, WriteOptions o = {}) {
		WriteBatch b;
		b.put(key, value);
		return write(b, o);
	}
	Status del(std::string_view key, WriteOptions o = {}) {
		WriteBatch b;
		b.del(key);
		return write(b, o);
	}
};

} // namespace lsmkv
