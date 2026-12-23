// Interleaved transactions with random commits, aborts, checkpoints and power losses.
//
// Locks are held until the end of a transaction, so the committed state is the result of
// applying whole transactions in commit order. After a crash it must be a prefix of that
// order which includes every synced commit, with no trace of aborted or open transactions.
#include "engines.hpp"

struct Active {
	BTreeDB::TxnId id;
	WriteBatch	   writes;
};

static AriesInfo total;
static uint64_t	 stolen = 0, conflicts = 0, crashes = 0;

static void run(uint64_t seed) {
	std::mt19937_64			rng(seed);
	FaultEnv				env;
	std::vector<WriteBatch> commits;
	uint64_t				synced = 0;

	for (int round = 0; round < 6; ++round) {
		std::unique_ptr<KVStore> kv;
		if (rng() % 3 == 0)
			env.power_off_after(static_cast<int64_t>(rng() % 60)); // may hit redo or undo
		if (Status s = open_btree(env, &kv); !s.is_ok()) {
			CHECK(s.code() == Status::Code::kIOError);
			kv.reset();
			env.crash(rng);
			++crashes;
			continue;
		}
		env.power_off_after(-1);
		auto& db = static_cast<BTreeDB&>(*kv);
		auto& i	 = db.recovery_info();
		total.redone += i.redone, total.skipped += i.skipped;
		total.undone += i.undone, total.losers += i.losers;

		std::string number;
		Status		s = db.get("#", &number);
		uint64_t	n = s.is_ok() ? std::stoull(number) : 0;
		CHECK(synced <= n && n <= commits.size());
		State want;
		for (uint64_t c = 0; c < n; ++c)
			apply_batch(commits[c], &want);
		CHECK(dump(db) == want);
		CHECK(db.verify().is_ok());
		commits.resize(n);
		synced = n;

		if (rng() % 2 == 0)
			env.power_off_after(static_cast<int64_t>(rng() % 300));
		std::vector<Active> active;
		for (uint64_t steps = rng() % 600; steps > 0; --steps) {
			if (active.size() < 4 && rng() % 8 == 0)
				active.push_back({db.begin(), {}});
			if (active.empty())
				continue;
			size_t	which = rng() % active.size();
			Active& t	  = active[which];
			auto	what  = rng() % 40;
			if (what == 0) {
				s = db.checkpoint();
			} else if (what == 1) {
				s = db.abort(t.id);
				active.erase(active.begin() + static_cast<long>(which));
			} else if (what == 2) {
				t.writes.put("#", std::to_string(commits.size() + 1));
				s = db.put(t.id, "#", std::to_string(commits.size() + 1));
				if (s.is_ok()) {
					commits.push_back(t.writes);
					const bool sync = rng() % 3 == 0;
					s				= db.commit(t.id, {sync});
					if (s.is_ok() && sync)
						synced = commits.size();
				}
				active.erase(active.begin() + static_cast<long>(which));
			} else {
				std::string key = "k" + std::to_string(rng() % 400);
				if (rng() % 4 == 0) {
					s = db.del(t.id, key);
					if (s.is_ok())
						t.writes.del(key);
				} else {
					std::string v(rng() % 900, static_cast<char>('a' + rng() % 26));
					s = db.put(t.id, key, v);
					if (s.is_ok())
						t.writes.put(key, v);
				}
			}
			if (s.is_busy())
				++conflicts;
			else if (!s.is_ok())
				break;
		}
		stolen += db.stolen_pages();
		kv.reset();
		env.crash(rng);
		++crashes;
	}
}

static void test_isolation() {
	FaultEnv				 env;
	std::unique_ptr<KVStore> kv;
	CHECK(open_btree(env, &kv).is_ok());
	auto&		db = static_cast<BTreeDB&>(*kv);
	std::string v;
	CHECK(db.put("a", "1").is_ok());
	auto t1 = db.begin(), t2 = db.begin();
	CHECK(db.put(t1, "a", "2").is_ok());
	CHECK(db.get(t1, "a", &v).is_ok() && v == "2"); // sees its own write
	CHECK(db.get(t2, "a", &v).is_busy());
	CHECK(db.put(t2, "a", "3").is_busy());
	CHECK(db.get("a", &v).is_busy());
	CHECK(db.scan("a", "b", [](auto, auto) { return true; }).is_busy());
	CHECK(db.put(t2, "b", "x").is_ok());
	CHECK(db.abort(t1).is_ok());
	CHECK(db.get(t2, "a", &v).is_ok() && v == "1"); // rolled back and unlocked
	CHECK(db.commit(t2).is_ok());
	CHECK(db.get("b", &v).is_ok() && v == "x");
	CHECK(!db.put(t1, "a", "4").is_ok()); // finished transaction
	CHECK(!db.put("k", std::string(2000, 'x')).is_ok());
	CHECK(db.put("k", std::string(999, 'x')).is_ok()); // still usable after a rejected write
}

// A rollback interrupted by a crash must continue where it stopped: that is what CLRs are for.
static void test_undo_resumes() {
	FaultEnv				 env;
	std::unique_ptr<KVStore> kv;
	CHECK(open_btree(env, &kv).is_ok());
	auto& db = static_cast<BTreeDB&>(*kv);
	auto  t	 = db.begin();
	for (int i = 0; i < 200; ++i)
		CHECK(db.put(t, std::to_string(i), std::string(50, 'x')).is_ok());
	CHECK(db.checkpoint().is_ok());
	kv.reset(); // the process dies; the operating system survives
	env.power_off_after(120);
	CHECK(!open_btree(env, &kv).is_ok()); // dies again in the middle of undo
	env.power_off_after(-1);
	CHECK(open_btree(env, &kv).is_ok());
	const uint64_t undone = static_cast<BTreeDB&>(*kv).recovery_info().undone;
	CHECK(undone > 0 && undone < 120);
	CHECK(dump(*kv).empty());
}

int main(int argc, char** argv) {
	const uint64_t seeds = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 400;
	test_isolation();
	test_undo_resumes();
	for (uint64_t seed = 0; seed < seeds; ++seed)
		run(seed);
	auto u = [](uint64_t x) { return static_cast<unsigned long long>(x); };
	std::printf("test_aries: ok (%llu crashes, %llu losers, %llu undone, %llu redone, %llu already on disk, "
				"%llu dirty pages stolen, %llu lock conflicts)\n",
				u(crashes), u(total.losers), u(total.undone), u(total.redone), u(total.skipped), u(stolen), u(conflicts));
	// Make sure the interesting paths really ran.
	CHECK(total.losers > 0 && total.undone > 0 && total.redone > 0 && total.skipped > 0 && stolen > 0 && conflicts > 0);
}
