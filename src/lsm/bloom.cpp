#include "lsmkv/bloom.hpp"

#include <algorithm>

namespace lsmkv {
namespace {
// Kirsch-Mitzenmacher: k probes h1 + i*h2 from one 64-bit hash behave like k hash functions.
template <typename F> bool probes(uint64_t h, int k, uint64_t bits, F visit) {
	const uint64_t h1 = h & 0xffffffffu, h2 = (h >> 32) | 1;
	for (uint64_t i = 0; i < static_cast<uint64_t>(k); ++i)
		if (!visit((h1 + i * h2) % bits))
			return false;
	return true;
}
} // namespace

uint64_t bloom_hash(std::string_view key) {
	uint64_t h = 0xcbf29ce484222325u; // FNV-1a, then a finalizer to spread the bits
	for (char c : key)
		h = (h ^ static_cast<uint8_t>(c)) * 0x100000001b3u;
	h = (h ^ (h >> 33)) * 0xff51afd7ed558ccdu;
	h = (h ^ (h >> 33)) * 0xc4ceb9fe1a85ec53u;
	return h ^ (h >> 33);
}

std::string bloom_build(const std::vector<uint64_t>& hashes, int bits_per_key) {
	// The false-positive rate is minimal at k = ln 2 * bits/key.
	const int	   k	= std::clamp(static_cast<int>(bits_per_key * 0.69 + 0.5), 1, 30);
	const size_t   size = std::max<size_t>(8, (hashes.size() * static_cast<size_t>(bits_per_key) + 7) / 8);
	std::string	   f(size + 1, '\0');
	const uint64_t bits = size * 8;
	for (uint64_t h : hashes)
		probes(h, k, bits, [&](uint64_t b) {
			f[b / 8] = static_cast<char>(f[b / 8] | (1 << (b % 8)));
			return true;
		});
	f.back() = static_cast<char>(k);
	return f;
}

bool bloom_may_contain(std::string_view f, std::string_view key) {
	if (f.size() < 2)
		return true;
	return probes(bloom_hash(key), f.back(), (f.size() - 1) * 8,
				  [&](uint64_t b) { return ((f[b / 8] >> (b % 8)) & 1) != 0; });
}

} // namespace lsmkv
