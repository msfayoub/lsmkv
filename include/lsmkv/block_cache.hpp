#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace lsmkv {

class Block;

// Cache of decoded SSTable blocks with CLOCK (second chance) replacement.
//
// A hit only sets a reference bit, which is cheaper than LRU's list update. The hand clears
// set bits and evicts the first block whose bit is already clear. shared_ptr plays the role
// of a pin: an evicted block stays alive while a reader still uses it.
class BlockCache {
  public:
	explicit BlockCache(size_t capacity_bytes) : shard_capacity_(capacity_bytes / kShards) {}

	std::shared_ptr<const Block> get(uint64_t file, uint64_t offset);
	void insert(uint64_t file, uint64_t offset, std::shared_ptr<const Block> b, size_t bytes);

	uint64_t hits() const { return sum(&Shard::hits); }
	uint64_t misses() const { return sum(&Shard::misses); }
	size_t	 bytes() const { return sum(&Shard::used); }

  private:
	static constexpr size_t kShards = 8; // reduces lock contention between readers
	struct Key {
		uint64_t file, offset;
		bool	 operator==(const Key& o) const { return file == o.file && offset == o.offset; }
	};
	struct Hash {
		size_t operator()(const Key& k) const {
			uint64_t h = (k.file * 0x9e3779b97f4a7c15u) ^ k.offset;
			h		   = (h ^ (h >> 33)) * 0xff51afd7ed558ccdu;
			return h ^ (h >> 33);
		}
	};
	struct Slot {
		Key							 key{};
		std::shared_ptr<const Block> block; // null = free slot
		size_t						 bytes = 0;
		bool						 ref   = false;
	};
	struct Shard {
		mutable std::mutex					  mu;
		std::vector<Slot>					  ring;
		std::vector<size_t>					  free;
		std::unordered_map<Key, size_t, Hash> index;
		size_t								  hand = 0;
		uint64_t							  used = 0, hits = 0, misses = 0;
	};
	Shard&	 shard(const Key& k) { return shards_[(Hash{}(k) >> 48) % kShards]; }
	uint64_t sum(uint64_t Shard::*field) const;

	size_t					   shard_capacity_;
	std::array<Shard, kShards> shards_;
};

} // namespace lsmkv
