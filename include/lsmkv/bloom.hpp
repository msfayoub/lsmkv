#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lsmkv {

// Bloom filter: no false negatives; about 0.8% false positives at 10 bits per key.
uint64_t	bloom_hash(std::string_view key);
std::string bloom_build(const std::vector<uint64_t>& hashes, int bits_per_key);
bool		bloom_may_contain(std::string_view filter, std::string_view key);

} // namespace lsmkv
