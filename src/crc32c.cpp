#include "lsmkv/crc32c.hpp"

#include <array>

namespace lsmkv {
namespace {
constexpr std::array<uint32_t, 256> make_table() {
	std::array<uint32_t, 256> t{};
	for (uint32_t i = 0; i < 256; ++i) {
		uint32_t c = i;
		for (int k = 0; k < 8; ++k)
			c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1; // reflected polynomial
		t[i] = c;
	}
	return t;
}
constexpr auto kTable = make_table();
} // namespace

uint32_t crc32c(std::string_view data, uint32_t crc) {
	crc = ~crc;
	for (char ch : data)
		crc = kTable[(crc ^ static_cast<uint8_t>(ch)) & 0xff] ^ (crc >> 8);
	return ~crc;
}
} // namespace lsmkv
