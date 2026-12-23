#pragma once
#include "lsmkv/status.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lsmkv {

enum class ValueType : uint8_t { kDelete = 0, kPut = 1 };

struct WriteOp {
	ValueType	type;
	std::string key;
	std::string value; // empty for deletes
};

// Operations applied atomically: after a crash, either all of them are visible or none.
class WriteBatch {
  public:
	void put(std::string_view key, std::string_view value) {
		ops_.push_back({ValueType::kPut, std::string(key), std::string(value)});
	}
	void del(std::string_view key) { ops_.push_back({ValueType::kDelete, std::string(key), {}}); }

	const std::vector<WriteOp>& ops() const { return ops_; }

	// [first_seq u64][count u32] then per op: [type u8][key][value, puts only]
	std::string	  encode(uint64_t first_seq) const;
	static Status decode(std::string_view in, uint64_t* first_seq, WriteBatch* out);

  private:
	std::vector<WriteOp> ops_;
};

} // namespace lsmkv
