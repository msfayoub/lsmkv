// Randomized crash test of the guarantee documented in kv_store.hpp, on both engines.
//
// history[n] is the n-th batch; every batch also stores its number under the key "#". After
// each simulated power loss, the recovered store says it contains n batches, and must satisfy
//   1. acknowledged_sync <= n <= issued          (synced writes survive, nothing is invented)
//   2. content == result of the first n batches  (no holes, no half batches)
// Power fails at a random disk operation: during writes, flushes, compactions, splits,
// checkpoints, and during recovery itself. Some rounds end in a plain process restart, after
// which nothing may be missing and which must not weaken later guarantees.
#include "engines.hpp"

struct Totals {
	uint64_t crashes = 0, in_recovery = 0, lost = 0;
};

template <typename Open> static void run(Open open, uint64_t seed, Totals* t) {
	std::mt19937_64			rng(seed);
	FaultEnv				env;
	std::vector<WriteBatch> history;
	State					base; // state after the first `synced` batches
	uint64_t				synced = 0;
	bool					restarted = false;

	for (int round = 0; round < 8; ++round) {
		std::unique_ptr<KVStore> db;
		if (rng() % 3 == 0)
			env.power_off_after(static_cast<int64_t>(rng() % 25));
		if (Status s = open(env, &db); !s.is_ok()) {
			CHECK(s.code() == Status::Code::kIOError); // power loss, but never corruption
			db.reset();
			env.crash(rng);
			++t->crashes, ++t->in_recovery;
			restarted = false;
			continue;
		}
		env.power_off_after(-1);

		std::string number;
		Status		s = db->get("#", &number);
		CHECK(s.is_ok() || s.is_not_found());
		const uint64_t n = s.is_ok() ? std::stoull(number) : 0;
		CHECK(synced <= n && n <= history.size());
		CHECK(!restarted || n == history.size());
		State want = base;
		for (uint64_t i = synced; i < n; ++i)
			apply_batch(history[i], &want);
		CHECK(dump(*db) == want);
		if (auto* b = dynamic_cast<BTreeDB*>(db.get()))
			CHECK(b->verify().is_ok());
		t->lost += history.size() - n;

		// Lost batches are gone for good; what was recovered is durable from here on.
		history.resize(n);
		base   = std::move(want);
		synced = n;

		if (rng() % 2 == 0)
			env.power_off_after(static_cast<int64_t>(rng() % 400));
		bool ok = true;
		for (uint64_t left = rng() % 150; ok && left > 0; --left) {
			WriteBatch b;
			for (uint64_t k = 1 + rng() % 4; k > 0; --k) {
				std::string key = "k" + std::to_string(rng() % 300);
				if (rng() % 4 == 0)
					b.del(key);
				else
					b.put(key, std::string(rng() % 600, static_cast<char>('a' + rng() % 26)));
			}
			b.put("#", std::to_string(history.size() + 1));
			history.push_back(b);
			const bool sync = rng() % 6 == 0;
			ok				= db->write(b, {sync}).is_ok(); // after an error the outcome is unknown
			if (ok && sync) {
				for (uint64_t i = synced; i < history.size(); ++i)
					apply_batch(history[i], &base);
				synced = history.size();
			}
		}
		db.reset();
		restarted = ok && rng() % 4 == 0;
		if (!restarted) {
			env.crash(rng);
			++t->crashes;
		}
		env.power_off_after(-1);
	}
}

int main(int argc, char** argv) {
	const uint64_t seeds = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 400;
	const uint64_t first = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 0;
	auto		   lsm	 = [](Env& e, std::unique_ptr<KVStore>* d) { return open_lsm(e, d); };
	// With a background thread, writes reach a new log while the old memtable is still being
	// flushed. Timing varies, so a failing seed here may not repeat.
	auto   lsm_bg = [](Env& e, std::unique_ptr<KVStore>* d) { return open_lsm(e, d, true); };
	Totals a, b, c;
	for (uint64_t seed = first; seed < first + seeds; ++seed) {
		run(lsm, seed, &a);
		run(open_btree, seed, &b);
		run(lsm_bg, seed, &c);
	}
	for (auto& [name, t] : {std::pair("lsm", a), std::pair("btree", b), std::pair("lsm+thread", c)})
		std::printf("test_crash %s: ok (%llu crashes, %llu of them during recovery, %llu unsynced batches lost)\n",
					name, static_cast<unsigned long long>(t.crashes), static_cast<unsigned long long>(t.in_recovery),
					static_cast<unsigned long long>(t.lost));
}
