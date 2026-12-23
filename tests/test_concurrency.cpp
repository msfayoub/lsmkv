// Concurrent writers, readers, scans and snapshots during background flushes and compactions.
// Build with -DLSMKV_SANITIZE=thread to check for data races.
#include "engines.hpp"

#include <thread>

int main() {
	FaultEnv				 env;
	std::unique_ptr<KVStore> kv;
	CHECK(open_lsm(env, &kv, true).is_ok());
	auto&					 db = static_cast<DB&>(*kv);
	constexpr int			 kWriters = 4, kBatches = 1500;
	std::atomic<bool>		 stop{false};
	std::vector<std::thread> writers, readers;

	// Every batch writes the same number to two keys, so readers can detect a torn batch.
	for (int w = 0; w < kWriters; ++w)
		writers.emplace_back([&, w] {
			for (int i = 1; i <= kBatches; ++i) {
				WriteBatch	b;
				std::string v = std::to_string(i), id = std::to_string(w);
				b.put("a" + id, v);
				b.put("pad" + std::to_string(i % 50) + "-" + id, std::string(60, 'p'));
				b.put("z" + id, v);
				CHECK(db.write(b, {i % 50 == 0}).is_ok());
				std::string got;
				CHECK(db.get("a" + id, &got).is_ok() && got == v); // reads its own write
			}
		});
	for (int r = 0; r < 3; ++r)
		readers.emplace_back([&, r] {
			std::vector<int> last(kWriters, 0);
			while (!stop) {
				auto  snap = db.snapshot();
				State s;
				CHECK(db.scan("", "\xff", [&](auto k, auto v) { return s.emplace(k, v).second; }, snap.get()).is_ok());
				for (int w = 0; w < kWriters; ++w) {
					std::string id = std::to_string(w), v;
					CHECK(s["a" + id] == s["z" + id]); // batches are atomic
					int now = s["a" + id].empty() ? 0 : std::stoi(s["a" + id]);
					CHECK(now >= last[static_cast<size_t>(w)]); // time does not run backwards
					last[static_cast<size_t>(w)] = now;
					Status g = db.get("a" + id, &v, snap.get());
					CHECK(now == 0 ? g.is_not_found() : g.is_ok() && v == s["a" + id]);
				}
			}
		});
	for (auto& t : writers)
		t.join();
	stop = true;
	for (auto& t : readers)
		t.join();
	CHECK(db.flush().is_ok() && db.wait_idle().is_ok());
	State before = dump(db);
	CHECK(db.last_sequence() == uint64_t{3} * kWriters * kBatches);
	kv.reset();
	CHECK(open_lsm(env, &kv, true).is_ok());
	CHECK(dump(*kv) == before);
	std::puts("test_concurrency: ok");
}
