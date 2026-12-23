#include "lsmkv/wal.hpp"

#include "lsmkv/coding.hpp"
#include "lsmkv/crc32c.hpp"

namespace lsmkv {

std::string wal_encode(std::string_view payload) {
	std::string body;
	put_fixed<uint32_t>(&body, static_cast<uint32_t>(payload.size()));
	body.append(payload);

	std::string rec;
	rec.reserve(kWalHeaderSize + payload.size());
	put_fixed<uint32_t>(&rec, crc32c(body));
	rec.append(body);
	return rec;
}

size_t wal_replay(std::string_view log, const std::function<bool(std::string_view)>& on_record) {
	size_t valid = 0;
	while (true) {
		std::string_view in	 = log.substr(valid);
		uint32_t		 crc = 0, len = 0;
		if (!get_fixed(&in, &crc) || !get_fixed(&in, &len) || in.size() < len)
			return valid;
		if (crc32c(log.substr(valid + 4, 4 + size_t{len})) != crc)
			return valid;
		if (!on_record(in.substr(0, len)))
			return valid;
		valid += kWalHeaderSize + len;
	}
}

} // namespace lsmkv
