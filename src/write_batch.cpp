#include "lsmkv/write_batch.hpp"

#include "lsmkv/coding.hpp"

namespace lsmkv {

std::string WriteBatch::encode(uint64_t first_seq) const {
	std::string out;
	put_fixed<uint64_t>(&out, first_seq);
	put_fixed<uint32_t>(&out, static_cast<uint32_t>(ops_.size()));
	for (const auto& op : ops_) {
		out.push_back(static_cast<char>(op.type));
		put_string(&out, op.key);
		if (op.type == ValueType::kPut)
			put_string(&out, op.value);
	}
	return out;
}

Status WriteBatch::decode(std::string_view in, uint64_t* first_seq, WriteBatch* out) {
	const Status bad   = Status::corruption("malformed write batch");
	uint32_t	 count = 0;
	out->ops_.clear();
	if (!get_fixed(&in, first_seq) || !get_fixed(&in, &count))
		return bad;
	for (uint32_t i = 0; i < count; ++i) {
		uint8_t			 type = 0;
		std::string_view key, value;
		if (!get_fixed(&in, &type) || type > 1 || !get_string(&in, &key))
			return bad;
		if (type == static_cast<uint8_t>(ValueType::kPut)) {
			if (!get_string(&in, &value))
				return bad;
			out->put(key, value);
		} else {
			out->del(key);
		}
	}
	return in.empty() ? Status::ok() : bad;
}

} // namespace lsmkv
