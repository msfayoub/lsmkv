#include "lsmkv/block_cache.hpp"

namespace lsmkv {

std::shared_ptr<const Block> BlockCache::get(uint64_t file, uint64_t offset) {
	Key							k{file, offset};
	Shard&						s = shard(k);
	std::lock_guard<std::mutex> l(s.mu);
	auto						it = s.index.find(k);
	if (it == s.index.end()) {
		++s.misses;
		return nullptr;
	}
	++s.hits;
	s.ring[it->second].ref = true;
	return s.ring[it->second].block;
}

void BlockCache::insert(uint64_t file, uint64_t offset, std::shared_ptr<const Block> b, size_t bytes) {
	Key							k{file, offset};
	Shard&						s = shard(k);
	std::lock_guard<std::mutex> l(s.mu);
	if (bytes > shard_capacity_ || s.index.count(k) != 0)
		return;
	while (s.used + bytes > shard_capacity_) { // ends: every pass clears bits or frees bytes
		Slot& v = s.ring[s.hand];
		if (v.block && !v.ref) {
			s.used -= v.bytes;
			s.index.erase(v.key);
			v.block.reset();
			s.free.push_back(s.hand);
		}
		v.ref  = false;
		s.hand = (s.hand + 1) % s.ring.size();
	}
	if (s.free.empty()) {
		s.free.push_back(s.ring.size());
		s.ring.emplace_back();
	}
	size_t i = s.free.back();
	s.free.pop_back();
	s.ring[i]  = Slot{k, std::move(b), bytes, false}; // must be hit once to earn a second chance
	s.index[k] = i;
	s.used += bytes;
}

uint64_t BlockCache::sum(uint64_t Shard::*field) const {
	uint64_t n = 0;
	for (auto& s : shards_) {
		std::lock_guard<std::mutex> l(s.mu);
		n += s.*field;
	}
	return n;
}

} // namespace lsmkv
