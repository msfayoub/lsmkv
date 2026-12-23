// Functional tests against std::map, run on both engines.
#include "engines.hpp"

#include <filesystem>
#include <unistd.h>

template <typename Open> static void test_model(Open open, uint64_t seed) {
	FaultEnv				 env;
	std::unique_ptr<KVStore> db;
	State					 model;
	std::mt19937_64			 rng(seed);
	CHECK(open(env, &db).is_ok());
	for (int i = 0; i < 20000; ++i) {
		std::string key = "k" + std::to_string(rng() % 700);
		switch (rng() % 8) {
		case 0:
			CHECK(db->del(key).is_ok());
			model.erase(key);
			break;
		case 1:
		case 2: {
			std::string v;
			Status		s  = db->get(key, &v);
			auto		it = model.find(key);
			CHECK(it == model.end() ? s.is_not_found() : s.is_ok() && v == it->second);
			break;
		}
		case 3: {
			std::string lo = "k" + std::to_string(rng() % 700), hi = "k" + std::to_string(rng() % 700);
			auto		it = model.lower_bound(lo);
			size_t		n  = 0;
			CHECK(db->scan(lo, hi, [&](auto k, auto v) {
						CHECK(it != model.end() && it->first == k && it->second == v);
						++it;
						return ++n < 20;
					}).is_ok());
			CHECK(n == 20 || it == model.end() || it->first >= hi);
			break;
		}
		default: {
			std::string v(rng() % 300, static_cast<char>('a' + rng() % 26));
			CHECK(db->put(key, v).is_ok());
			model[key] = v;
		}
		}
		if (i % 3000 == 2999) {
			db.reset();
			CHECK(open(env, &db).is_ok());
		}
		if (i % 1000 == 999) {
			CHECK(dump(*db) == model);
			if (auto* b = dynamic_cast<BTreeDB*>(db.get()))
				CHECK(b->verify().is_ok());
		}
	}
	// Keys with zero bytes, the empty key, empty values.
	CHECK(db->put(std::string("\0\0x", 3), std::string("\0\xff", 2)).is_ok());
	CHECK(db->put("", "").is_ok());
	std::string v = "x";
	CHECK(db->get("", &v).is_ok() && v.empty());
	CHECK(db->get(std::string("\0\0x", 3), &v).is_ok() && v == std::string("\0\xff", 2));
	CHECK(!db->write(WriteBatch{}, {}).is_ok());
}

// After an I/O error the store refuses writes, and reopening recovers.
template <typename Open> static void test_sticky_error(Open open) {
	for (int at = 0; at < 2; ++at) { // the append fails, then the sync fails
		FaultEnv				 env;
		std::unique_ptr<KVStore> db;
		CHECK(open(env, &db).is_ok());
		CHECK(db->put("a", "1", {true}).is_ok());
		env.fail_once(at);
		CHECK(!db->put("b", "2", {true}).is_ok());
		CHECK(!db->put("c", "3", {true}).is_ok()); // the disk works again, still refused
		db.reset();
		CHECK(open(env, &db).is_ok());
		std::string v;
		CHECK(db->get("a", &v).is_ok() && v == "1");
		CHECK(db->put("c", "3", {true}).is_ok());
		db.reset();
		CHECK(open(env, &db).is_ok());
		CHECK(db->get("c", &v).is_ok() && v == "3");
	}
}

static void test_snapshots() {
	FaultEnv				 env;
	std::unique_ptr<KVStore> kv;
	CHECK(open_lsm(env, &kv).is_ok());
	auto&										  db = static_cast<DB&>(*kv);
	std::mt19937_64								  rng(5);
	State										  model;
	std::vector<std::pair<std::shared_ptr<const Snapshot>, State>> snaps;
	for (int i = 0; i < 6000; ++i) {
		std::string k = "k" + std::to_string(rng() % 100), v = std::to_string(i);
		if (rng() % 3 == 0) {
			CHECK(db.del(k).is_ok());
			model.erase(k);
		} else {
			CHECK(db.put(k, v).is_ok());
			model[k] = v;
		}
		if (i % 500 == 0)
			snaps.emplace_back(db.snapshot(), model);
		if (i % 700 == 0 && snaps.size() > 3)
			snaps.erase(snaps.begin() + static_cast<long>(rng() % snaps.size()));
	}
	for (auto& [snap, want] : snaps) { // compaction must have kept what each one sees
		State got;
		CHECK(db.scan("", "\xff", [&](auto k, auto v) { return got.emplace(k, v).second; }, snap.get()).is_ok());
		CHECK(got == want);
	}
	snaps.clear();
}

// Deleting everything must eventually free the space.
static void test_space_reclaimed() {
	FaultEnv				 env;
	std::unique_ptr<KVStore> kv;
	CHECK(open_lsm(env, &kv).is_ok());
	auto& db = static_cast<DB&>(*kv);
	for (int round = 0; round < 30; ++round)
		for (int i = 0; i < 200; ++i)
			CHECK(db.put("k" + std::to_string(i), std::string(100, 'x')).is_ok());
	for (int i = 0; i < 200; ++i)
		CHECK(db.del("k" + std::to_string(i)).is_ok());
	for (int i = 0; i < 2000; ++i) // unrelated writes keep compaction going
		CHECK(db.put("k" + std::to_string(i % 200) + "x", "y").is_ok());
	std::vector<std::string> names;
	CHECK(env.list_dir("db", &names).is_ok());
	size_t total = 0, files = 0;
	for (auto n : db.files_per_level())
		files += n;
	for (auto& n : names) {
		std::string d;
		CHECK(env.read_file("db/" + n, &d).is_ok());
		total += d.size();
	}
	CHECK(names.size() == files + 2); // plus MANIFEST and one log: no leaked files
	CHECK(total < 25000);			  // 600 kB were written
}

static void test_real_files() {
	const std::string dir =
		(std::filesystem::temp_directory_path() / ("lsmkv_test_" + std::to_string(::getpid()))).string();
	for (int engine = 0; engine < 2; ++engine) {
		std::filesystem::remove_all(dir);
		auto open = [&](std::unique_ptr<KVStore>* out) {
			std::unique_ptr<DB>		 a;
			std::unique_ptr<BTreeDB> b;
			Status s = engine == 0 ? DB::open(dir, &a) : BTreeDB::open(dir, &b);
			if (engine == 0)
				*out = std::move(a);
			else
				*out = std::move(b);
			return s;
		};
		State model;
		for (int round = 0; round < 3; ++round) {
			std::unique_ptr<KVStore> db, second;
			CHECK(open(&db).is_ok());
			CHECK(open(&second).is_busy()); // one owner per directory
			CHECK(dump(*db) == model);
			for (int i = 0; i < 20000; ++i) {
				std::string k = std::to_string(i * 7919 % 30011), v = std::to_string(i + round);
				CHECK(db->put(k, v).is_ok());
				model[k] = v;
			}
		}
	}
	std::filesystem::remove_all(dir);
}

int main() {
	auto lsm = [](Env& e, std::unique_ptr<KVStore>* d) { return open_lsm(e, d); };
	for (uint64_t seed = 0; seed < 5; ++seed) {
		test_model(lsm, seed);
		test_model(open_btree, seed);
	}
	test_sticky_error(lsm);
	test_sticky_error(open_btree);
	test_snapshots();
	test_space_reclaimed();
	test_real_files();
	std::puts("test_engines: ok");
}
