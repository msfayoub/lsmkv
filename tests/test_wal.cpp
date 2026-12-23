#include "check.hpp"
#include "lsmkv/crc32c.hpp"
#include "lsmkv/wal.hpp"
#include "lsmkv/write_batch.hpp"

#include <vector>

using namespace lsmkv;

static std::vector<std::string> replay(std::string_view log, size_t* valid) {
	std::vector<std::string> out;
	*valid = wal_replay(log, [&](std::string_view p) {
		out.emplace_back(p);
		return true;
	});
	return out;
}

int main() {
	CHECK(crc32c("123456789") == 0xE3069283u); // published check value
	CHECK(crc32c("6789", crc32c("12345")) == crc32c("123456789"));

	const std::vector<std::string> recs = {"alpha", "", std::string(300, 'x'), std::string("a\0b", 3)};
	std::string					   log;
	std::vector<size_t>			   ends;
	for (const auto& r : recs) {
		log += wal_encode(r);
		ends.push_back(log.size());
	}
	auto complete = [&](size_t n) { // records that end at or before byte n
		size_t c = 0;
		while (c < ends.size() && ends[c] <= n)
			++c;
		return c;
	};

	// Truncate at every byte offset: exactly the complete records survive.
	for (size_t cut = 0; cut <= log.size(); ++cut) {
		size_t valid = 0;
		auto   got	 = replay(std::string_view(log).substr(0, cut), &valid);
		size_t n	 = complete(cut);
		CHECK(got == std::vector<std::string>(recs.begin(), recs.begin() + static_cast<long>(n)));
		CHECK(valid == (n == 0 ? 0 : ends[n - 1]));
	}

	// Flip every single bit: replay stops exactly at the damaged record.
	for (size_t bit = 0; bit < log.size() * 8; ++bit) {
		std::string bad = log;
		bad[bit / 8]	= static_cast<char>(bad[bit / 8] ^ (1 << (bit % 8)));
		size_t valid	= 0;
		CHECK(replay(bad, &valid).size() == complete(bit / 8));
	}

	// A zero-filled tail is not a run of valid empty records.
	size_t valid = 0;
	CHECK(replay(log + std::string(64, '\0'), &valid).size() == recs.size());
	CHECK(valid == log.size());

	// Batch decoding rejects every strict prefix.
	WriteBatch b, d;
	b.put("k1", "v1");
	b.del("k2");
	b.put("", "");
	std::string enc = b.encode(42);
	uint64_t	seq = 0;
	CHECK(WriteBatch::decode(enc, &seq, &d).is_ok());
	CHECK(seq == 42 && d.ops().size() == 3 && d.ops()[1].type == ValueType::kDelete);
	for (size_t n = 0; n < enc.size(); ++n)
		CHECK(!WriteBatch::decode(std::string_view(enc).substr(0, n), &seq, &d).is_ok());
	std::puts("test_wal: ok");
}
