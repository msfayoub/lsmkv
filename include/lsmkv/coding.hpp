#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace lsmkv {

// Fixed-width little-endian integers, independent of host byte order and alignment.
template <typename T> void put_fixed(std::string* dst, T v) {
	for (size_t i = 0; i < sizeof(T); ++i)
		dst->push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}

// Consumes sizeof(T) bytes from the front of *in; false if there are not enough.
template <typename T> bool get_fixed(std::string_view* in, T* v) {
	if (in->size() < sizeof(T))
		return false;
	*v = 0;
	for (size_t i = 0; i < sizeof(T); ++i)
		*v = static_cast<T>(*v | (static_cast<T>(static_cast<uint8_t>((*in)[i])) << (8 * i)));
	in->remove_prefix(sizeof(T));
	return true;
}

inline void put_varint(std::string* dst, uint32_t v) {
	for (; v >= 128; v >>= 7)
		dst->push_back(static_cast<char>(v | 128));
	dst->push_back(static_cast<char>(v));
}

inline bool get_varint(std::string_view* in, uint32_t* v) {
	*v = 0;
	for (unsigned shift = 0; shift <= 28 && !in->empty(); shift += 7) {
		auto b = static_cast<uint8_t>(in->front());
		in->remove_prefix(1);
		*v |= static_cast<uint32_t>(b & 127) << shift;
		if (b < 128)
			return true;
	}
	return false;
}

inline void put_string(std::string* dst, std::string_view s) {
	put_fixed<uint32_t>(dst, static_cast<uint32_t>(s.size()));
	dst->append(s);
}

inline bool get_string(std::string_view* in, std::string_view* s) {
	uint32_t n = 0;
	if (!get_fixed(in, &n) || in->size() < n)
		return false;
	*s = in->substr(0, n);
	in->remove_prefix(n);
	return true;
}

} // namespace lsmkv
