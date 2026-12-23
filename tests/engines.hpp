#pragma once
#include "check.hpp"
#include "lsmkv/btree/btree_db.hpp"
#include "lsmkv/db.hpp"
#include "lsmkv/fault_env.hpp"

#include <map>

// Both engines with tiny limits, so that flushes, compactions, page evictions, splits and
// checkpoints happen constantly even in short tests.
using namespace lsmkv;
using State = std::map<std::string, std::string>;

inline Status open_lsm(Env& env, std::unique_ptr<KVStore>* out, bool background = false) {
	Options o;
	o.memtable_bytes = 3000;
	o.block_bytes	 = 200;
	o.file_bytes	 = 1500;
	o.level1_bytes	 = 4000;
	o.cache_bytes	 = 16000;
	o.l0_compact	 = 3;
	o.l0_stop		 = 5;
	o.background	 = background;
	std::unique_ptr<DB> db;
	Status				s = DB::open("db", &db, env, o);
	*out				  = std::move(db);
	return s;
}

inline Status open_btree(Env& env, std::unique_ptr<KVStore>* out) {
	BTreeOptions o;
	o.pool_pages	   = 32;
	o.segment_bytes	   = 20000;
	o.checkpoint_bytes = 60000;
	std::unique_ptr<BTreeDB> db;
	Status					 s = BTreeDB::open("db", &db, env, o);
	*out					   = std::move(db);
	return s;
}

inline State dump(KVStore& db) {
	State s;
	CHECK(db.scan("", "\xff", [&](auto k, auto v) {
				CHECK(s.empty() || s.rbegin()->first < k);
				s.emplace(k, v);
				return true;
			}).is_ok());
	return s;
}

inline void apply_batch(const WriteBatch& b, State* s) {
	for (const auto& op : b.ops())
		if (op.type == ValueType::kPut)
			(*s)[op.key] = op.value;
		else
			s->erase(op.key);
}
