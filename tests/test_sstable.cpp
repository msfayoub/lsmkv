#include "check.hpp"
#include "lsmkv/bloom.hpp"
#include "lsmkv/fault_env.hpp"
#include "lsmkv/sstable.hpp"

using namespace lsmkv;

static std::string name(int i) {
	char b[16];
	std::snprintf(b, sizeof b, "k%06d", i);
	return b;
}

static void test_bloom() {
	std::vector<uint64_t> h;
	for (int i = 0; i < 10000; ++i)
		h.push_back(bloom_hash(name(i)));
	std::string f = bloom_build(h, 10);
	for (int i = 0; i < 10000; ++i)
		CHECK(bloom_may_contain(f, name(i))); // never a false negative
	int fp = 0;
	for (int i = 10000; i < 110000; ++i)
		fp += bloom_may_contain(f, name(i));
	std::printf("bloom false positives: %.2f%% (theory 0.82%%)\n", fp / 1000.0);
	CHECK(fp < 1200);
}

static void test_table() {
	FaultEnv					  env;
	std::unique_ptr<WritableFile> f;
	CHECK(env.create("t", &f).is_ok());
	TableBuilder b(*f, 256, 10);
	// Even keys only, two versions each: a put at 2i+2 over a delete at 2i+1.
	const int n = 2000;
	for (int i = 0; i < n; i += 2) {
		CHECK(b.add(name(i), static_cast<uint64_t>(2 * i + 2), ValueType::kPut, "v" + std::to_string(i)).is_ok());
		CHECK(b.add(name(i), static_cast<uint64_t>(2 * i + 1), ValueType::kDelete, "").is_ok());
	}
	CHECK(b.finish().is_ok());
	CHECK(b.smallest() == name(0) && b.largest() == name(n - 2));

	BlockCache			   cache(1 << 20);
	std::unique_ptr<Table> t;
	CHECK(Table::open(env, "t", 1, b.size(), &cache, &t).is_ok());
	for (int pass = 0; pass < 2; ++pass)
		for (int i = 0; i < n; ++i) {
			Lookup		r;
			std::string v;
			CHECK(t->get(name(i), 1 << 30, &r, &v).is_ok());
			CHECK(r == (i % 2 == 0 ? Lookup::kFound : Lookup::kAbsent));
			CHECK(i % 2 != 0 || v == "v" + std::to_string(i));
			CHECK(t->get(name(i), static_cast<uint64_t>(2 * i + 1), &r, &v).is_ok());
			CHECK(r == (i % 2 == 0 ? Lookup::kDeleted : Lookup::kAbsent));
			CHECK(t->get(name(i), static_cast<uint64_t>(2 * i), &r, &v).is_ok() && r == Lookup::kAbsent);
		}
	CHECK(cache.hits() > cache.misses());

	auto it = t->iterator();
	it->seek(name(501), 1 << 30); // absent: lands on the next key
	CHECK(it->valid() && it->key() == name(502) && it->type() == ValueType::kPut);
	int count = 0;
	for (it->seek_to_first(); it->valid(); it->next())
		++count;
	CHECK(count == n && it->status().is_ok());

	// Damage any single byte: the table must report it, never return wrong data.
	std::string data;
	CHECK(env.read_file("t", &data).is_ok());
	for (size_t i = 0; i < data.size(); i += 7) {
		std::string bad = data;
		bad[i]			= static_cast<char>(bad[i] ^ 0x40);
		std::unique_ptr<WritableFile> g;
		CHECK(env.create("bad", &g).is_ok() && g->append(bad).is_ok());
		std::unique_ptr<Table> u;
		Status				   s = Table::open(env, "bad", 2, bad.size(), nullptr, &u);
		if (s.is_ok()) {
			auto j = u->iterator();
			for (j->seek_to_first(); j->valid();)
				j->next();
			s = j->status();
		}
		CHECK(s.code() == Status::Code::kCorruption);
	}
}

static void test_clock_cache() {
	auto block = [] {
		std::shared_ptr<const Block> b;
		CHECK(Block::parse(std::string(4, '\0'), &b).is_ok());
		return b;
	};
	BlockCache c(8 * 1000); // 8 shards of 1000 bytes, 10 blocks each
	for (uint64_t i = 0; i < 10; ++i)
		c.insert(1, i, block(), 100);
	// Hot blocks are touched between insertions of blocks used only once: they must survive.
	int kept = 0;
	for (uint64_t i = 0; i < 1000; ++i) {
		for (uint64_t h = 0; h < 4; ++h)
			kept += c.get(1, h) != nullptr;
		c.insert(2, i, block(), 100);
		CHECK(c.bytes() <= 8000);
	}
	CHECK(kept == 4000);
}

int main() {
	test_bloom();
	test_table();
	test_clock_cache();
	std::puts("test_sstable: ok");
}
