#pragma once
#include "lsmkv/write_batch.hpp"

namespace lsmkv {

// Internal order: key ascending, then sequence number descending, so the newest version of a
// key comes first.
inline bool before(std::string_view k1, uint64_t s1, std::string_view k2, uint64_t s2) {
	int c = k1.compare(k2);
	return c < 0 || (c == 0 && s1 > s2);
}

// Forward iterator over key versions. Returned views are valid until the next move. After
// valid() becomes false, check status(): the end and an I/O error look the same otherwise.
class Iterator {
  public:
	virtual ~Iterator()										= default;
	virtual bool			 valid() const					= 0;
	virtual void			 seek_to_first()				= 0;
	virtual void			 seek(std::string_view, uint64_t) = 0; // first position >= (key, seq)
	virtual void			 next()							= 0;
	virtual std::string_view key() const					= 0;
	virtual uint64_t		 seq() const					= 0;
	virtual ValueType		 type() const					= 0;
	virtual std::string_view value() const					= 0;
	virtual Status			 status() const { return Status::ok(); }
};

} // namespace lsmkv
