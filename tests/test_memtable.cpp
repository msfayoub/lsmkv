#include "check.hpp"
#include "lsmkv/memtable.hpp"

#include <map>
#include <optional>

using namespace lsmkv;

int main() {
	// Compare with a reference model holding every version of every key.
	MemTable															  mem;
	std::map<std::string, std::map<uint64_t, std::optional<std::string>>> model;
	std::mt19937_64														  rng(1);
	constexpr uint64_t													  kOps = 50000;

	for (uint64_t seq = 1; seq <= kOps; ++seq) {
		std::string key = "k" + std::to_string(rng() % 500);
		if (rng() % 4 == 0) {
			mem.add(seq, ValueType::kDelete, key, "");
			model[key][seq] = std::nullopt;
		} else {
			std::string v = std::to_string(rng());
			mem.add(seq, ValueType::kPut, key, v);
			model[key][seq] = v;
		}
	}

	// Reads at random points in history, including keys that never existed.
	for (int i = 0; i < 50000; ++i) {
		std::string key	 = "k" + std::to_string(rng() % 520);
		uint64_t	snap = rng() % (kOps + 1);
		std::string v;
		Lookup		got = mem.get(key, snap, &v), want = Lookup::kAbsent;
		if (auto k = model.find(key); k != model.end()) {
			auto it = k->second.upper_bound(snap);
			if (it != k->second.begin()) {
				--it;
				want = it->second ? Lookup::kFound : Lookup::kDeleted;
				if (it->second)
					CHECK(v == *it->second);
			}
		}
		CHECK(got == want);
	}

	// Full iteration: key ascending, seq descending, nothing missing.
	auto it = mem.iterator();
	it->seek_to_first();
	for (const auto& [key, versions] : model)
		for (auto v = versions.rbegin(); v != versions.rend(); ++v, it->next())
			CHECK(it->valid() && it->key() == key && it->seq() == v->first);
	CHECK(!it->valid());
	std::puts("test_memtable: ok");
}
