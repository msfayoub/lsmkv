#pragma once
#include "lsmkv/block_cache.hpp"
#include "lsmkv/env.hpp"
#include "lsmkv/memtable.hpp"

namespace lsmkv {

// Immutable sorted file:
//
//   [data block]...  [bloom filter]  [index block]  [footer]
//
// Block:  entries, then u32 offsets of all entries, then u32 count (allows binary search)
// Entry:  varint key length, key, u64 (seq << 8 | type), varint value length, value
// Index:  a block with one entry per data block: its last (key, seq) -> (offset, size)
// Footer: filter offset/size, index offset/size, crc32c, magic
// Every block and the filter are followed by their crc32c.
class Block {
  public:
	static Status parse(std::string data, std::shared_ptr<const Block>* out);

	struct Entry {
		std::string_view key, value;
		uint64_t		 seq;
		ValueType		 type;
	};
	uint32_t count() const { return count_; }
	bool	 entry(uint32_t i, Entry* e) const;
	uint32_t lower_bound(std::string_view key, uint64_t seq) const; // count() if none
	size_t	 bytes() const { return data_.size() + sizeof(Block); }

  private:
	std::string data_;
	uint32_t	count_ = 0;
	size_t		offsets_ = 0;
};

class TableBuilder {
  public:
	TableBuilder(WritableFile& f, size_t block_bytes, int bloom_bits)
		: file_(f), block_bytes_(block_bytes), bloom_bits_(bloom_bits) {}

	// Entries must arrive in internal order.
	Status add(std::string_view key, uint64_t seq, ValueType type, std::string_view value);
	Status finish(); // writes everything and syncs the file

	uint64_t		   size() const { return offset_ + block_.data.size(); }
	const std::string& smallest() const { return smallest_; }
	const std::string& largest() const { return largest_; }

  private:
	struct BlockData {
		std::string			  data;
		std::vector<uint32_t> offsets;
		void add(std::string_view key, uint64_t seq, ValueType t, std::string_view value);
		std::string finish();
	};
	Status flush_block();
	Status emit(std::string_view data, uint64_t* offset);

	WritableFile&		  file_;
	size_t				  block_bytes_;
	int					  bloom_bits_;
	BlockData			  block_, index_;
	std::string			  buffer_; // pending output, to avoid one write call per block
	uint64_t			  offset_ = 0, last_seq_ = 0;
	std::vector<uint64_t> hashes_;
	std::string			  smallest_, largest_;
};

class Table {
  public:
	static Status open(Env& env, const std::string& path, uint64_t number, uint64_t size,
					   BlockCache* cache, std::unique_ptr<Table>* out);

	Status get(std::string_view key, uint64_t snapshot, Lookup* result, std::string* value) const;
	// Compaction reads every block once, so it bypasses the cache instead of flushing it.
	std::unique_ptr<Iterator> iterator(bool use_cache = true) const;

  private:
	class Iter;
	Status read_block(std::string_view handle, bool use_cache, std::shared_ptr<const Block>* b) const;
	Status read_checked(uint64_t offset, uint64_t size, std::string* out) const;

	std::unique_ptr<RandomFile>	 file_;
	uint64_t					 number_ = 0;
	BlockCache*					 cache_	 = nullptr;
	std::string					 filter_;
	std::shared_ptr<const Block> index_;
};

} // namespace lsmkv
