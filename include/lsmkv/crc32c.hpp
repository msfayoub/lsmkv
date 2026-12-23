#pragma once
#include <cstdint>
#include <string_view>

namespace lsmkv {
// CRC-32C (Castagnoli). Pass a previous result as `crc` to extend it.
uint32_t crc32c(std::string_view data, uint32_t crc = 0);
} // namespace lsmkv
