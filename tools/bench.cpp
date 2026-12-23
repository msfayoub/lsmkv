// Runs the same workload on both engines and prints a Markdown table.
//
//   lsmkv_bench <empty directory> [keys] [value bytes] [cache MiB]
//
// Both engines get the same amount of memory: the B+ tree one buffer pool, the LSM tree a
// block cache plus two memtables of 4 MiB. The OS page cache also holds data, so reads
// measure CPU and engine overhead rather than disk latency unless the data exceeds RAM.
#include "lsmkv/btree/btree_db.hpp"
#include "lsmkv/db.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>

using namespace lsmkv;
using Clock = std::chrono::steady_clock;

namespace {

uint64_t mix(uint64_t x) { // bijective: distinct inputs give distinct keys
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9u;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebu;
	return x ^ (x >> 31);
}
std::string key(uint64_t i) {
	char b[17];
	std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(mix(i)));
	return b;
}
void require(const Status& s) {
	if (!s.is_ok()) {
		std::fprintf(stderr, "error: %s\n", s.message().c_str());
		std::exit(1);
	}
}

struct Result {
	std::string name;
	double		ops = 0, p50 = 0, p99 = 0, p999 = 0; // per second; microseconds
};

template <typename F> Result measure(std::string name, uint64_t n, F op) {
	std::vector<uint32_t> ns(n);
	const auto			  start = Clock::now();
	auto				  last	= start;
	for (uint64_t i = 0; i < n; ++i) {
		op(i);
		auto now = Clock::now();
		ns[i]	 = static_cast<uint32_t>(std::min<int64_t>((now - last).count(), UINT32_MAX));
		last	 = now;
	}
	const double seconds = std::chrono::duration<double>(last - start).count();
	std::sort(ns.begin(), ns.end());
	auto at = [&](double q) { return ns[static_cast<size_t>(q * static_cast<double>(n - 1))] / 1000.0; };
	return {std::move(name), static_cast<double>(n) / seconds, at(0.5), at(0.99), at(0.999)};
}

struct Report {
	std::vector<Result> rows;
	double				write_amp_load = 0, write_amp_update = 0, space_amp = 0;
};

Report run(const std::string& dir, bool lsm, uint64_t n, size_t value_bytes, size_t cache_mib) {
	std::filesystem::remove_all(dir);
	std::unique_ptr<DB>		 a;
	std::unique_ptr<BTreeDB> b;
	if (lsm) {
		Options o;
		o.cache_bytes = (cache_mib << 20) - 2 * o.memtable_bytes;
		require(DB::open(dir, &a, posix_env(), o));
	} else {
		BTreeOptions o;
		o.pool_pages = (cache_mib << 20) / btree::kPageSize;
		require(BTreeDB::open(dir, &b, posix_env(), o));
	}
	KVStore& db		= lsm ? static_cast<KVStore&>(*a) : *b;
	auto	 settle = [&] { require(lsm ? a->wait_idle() : b->checkpoint()); };
	Env&	 env	= posix_env();

	Report		   r;
	std::string	   value(value_bytes, 'v'), out;
	const double   user = static_cast<double>(n) * static_cast<double>(16 + value_bytes);
	std::mt19937_64 rng(42);
	auto		   set_value = [&](uint64_t i) { std::snprintf(value.data(), value.size(), "%llu", static_cast<unsigned long long>(i)); };

	uint64_t w0 = env.bytes_written;
	r.rows.push_back(measure("Load, random keys", n, [&](uint64_t i) {
		set_value(i);
		require(db.put(key(i), value));
	}));
	settle();
	r.write_amp_load = static_cast<double>(env.bytes_written - w0) / user;

	w0 = env.bytes_written;
	r.rows.push_back(measure("Update, random keys", n / 2, [&](uint64_t i) {
		set_value(i);
		require(db.put(key(rng() % n), value));
	}));
	settle();
	r.write_amp_update = static_cast<double>(env.bytes_written - w0) / (user / 2);

	const uint64_t reads = std::min<uint64_t>(n, 500000);
	r.rows.push_back(measure("Read, existing key", reads, [&](uint64_t) { require(db.get(key(rng() % n), &out)); }));
	r.rows.push_back(measure("Read, missing key", reads, [&](uint64_t) {
		if (!db.get(key(n + rng() % n), &out).is_not_found())
			require(Status::corruption("found a key that was never written"));
	}));
	r.rows.push_back(measure("Scan, 100 keys", 20000, [&](uint64_t) {
		int c = 0;
		require(db.scan(key(rng() % n), "g", [&](auto, auto) { return ++c < 100; }));
	}));
	r.rows.push_back(measure("Durable write, 1 thread", 1000, [&](uint64_t i) {
		set_value(i);
		require(db.put(key(rng() % n), value, {true}));
	}));

	constexpr int			 kThreads = 16, kEach = 250;
	std::vector<std::thread> threads;
	const auto				 start = Clock::now();
	for (int t = 0; t < kThreads; ++t)
		threads.emplace_back([&, t] {
			for (int i = 0; i < kEach; ++i)
				require(db.put(key(static_cast<uint64_t>(t * kEach + i) % n), "v", {true}));
		});
	for (auto& t : threads)
		t.join();
	r.rows.push_back({"Durable write, 16 threads", kThreads * kEach / std::chrono::duration<double>(Clock::now() - start).count()});

	settle();
	uint64_t disk = 0;
	for (const auto& e : std::filesystem::directory_iterator(dir))
		disk += e.file_size();
	r.space_amp = static_cast<double>(disk) / user;
	a.reset();
	b.reset();
	std::filesystem::remove_all(dir);
	return r;
}

} // namespace

int main(int argc, char** argv) {
	if (argc < 2) {
		std::fprintf(stderr, "usage: lsmkv_bench <empty directory> [keys] [value bytes] [cache MiB]\n");
		return 2;
	}
	const std::string dir = argv[1];
	if (std::filesystem::exists(dir) && !std::filesystem::is_empty(dir)) {
		std::fprintf(stderr, "%s is not empty\n", dir.c_str());
		return 2;
	}
	auto		   arg = [&](int i, uint64_t d) { return argc > i ? std::strtoull(argv[i], nullptr, 10) : d; };
	const uint64_t n = std::max<uint64_t>(arg(2, 1000000), 1000), v = std::clamp<uint64_t>(arg(3, 100), 24, 900), c = std::max<uint64_t>(arg(4, 32), 16);
	std::printf("%llu keys, 16-byte keys, %llu-byte values (%.0f MiB), %llu MiB of memory per engine\n\n",
				static_cast<unsigned long long>(n), static_cast<unsigned long long>(v),
				static_cast<double>(n * (16 + v)) / (1 << 20), static_cast<unsigned long long>(c));
	std::filesystem::create_directories(dir);
	Report l = run(dir + "/lsm", true, n, v, c), b = run(dir + "/btree", false, n, v, c);
	std::printf("| Workload | LSM ops/s | B+ tree ops/s | LSM p50 / p99 / p99.9 (us) | B+ tree p50 / p99 / p99.9 (us) |\n|---|---|---|---|---|\n");
	for (size_t i = 0; i < l.rows.size(); ++i) {
		const Result &x = l.rows[i], &y = b.rows[i];
		std::printf("| %s | %.0f | %.0f |", x.name.c_str(), x.ops, y.ops);
		if (x.p50 > 0)
			std::printf(" %.1f / %.1f / %.1f | %.1f / %.1f / %.1f |\n", x.p50, x.p99, x.p999, y.p50, y.p99, y.p999);
		else
			std::printf(" | |\n");
	}
	std::printf("\n| Amplification | LSM | B+ tree |\n|---|---|---|\n");
	std::printf("| Write, load | %.1fx | %.1fx |\n", l.write_amp_load, b.write_amp_load);
	std::printf("| Write, update | %.1fx | %.1fx |\n", l.write_amp_update, b.write_amp_update);
	std::printf("| Space | %.2fx | %.2fx |\n", l.space_amp, b.space_amp);
}
