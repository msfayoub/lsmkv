#pragma once
#include "lsmkv/env.hpp"

#include <functional>

namespace lsmkv {

// Write-ahead log record:  [crc32c u32][length u32][payload]
// The CRC covers length and payload, so a corrupt length is detected too.
constexpr size_t kWalHeaderSize = 8;

std::string wal_encode(std::string_view payload);

// Calls on_record for each valid record from the start and stops at the first one that is
// incomplete, fails its checksum, or is rejected by on_record. Returns the byte length of
// the valid prefix.
//
// Records after a bad one are never used, even if intact: applying write n+1 without write n
// would produce a state that never existed.
size_t wal_replay(std::string_view log, const std::function<bool(std::string_view)>& on_record);

} // namespace lsmkv
