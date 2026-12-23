#pragma once
#include "lsmkv/iterator.hpp"

#include <atomic>
#include <memory>
#include <random>
#include <vector>

namespace lsmkv {

enum class Lookup { kFound, kDeleted, kAbsent };

// Sorted in-memory table: a skip list in internal order (see iterator.hpp).
//
// Updates and deletes insert a new version instead of overwriting, so older versions stay
// readable for snapshots. With branching probability 1/4, search and insert take O(log n)
// expected time.
//
// Concurrency: one writer at a time, any number of readers without locks. A node is fully
// built before a release store links it; readers follow links with acquire loads. Nodes are
// never moved or freed while the table exists.
class MemTable {
  public:
	MemTable();
	MemTable(const MemTable&)			 = delete;
	MemTable& operator=(const MemTable&) = delete;

	// (key, seq) must be unique.
	void add(uint64_t seq, ValueType type, std::string_view key, std::string_view value);

	// Newest version of key with version.seq <= snapshot. kDeleted differs from kAbsent: a
	// tombstone must stop the search before it reaches older data on disk.
	Lookup get(std::string_view key, uint64_t snapshot, std::string* value) const;

	std::unique_ptr<Iterator> iterator() const;

	bool   empty() const { return bytes() == 0; }
	size_t bytes() const { return bytes_.load(std::memory_order_relaxed); }

  private:
	static constexpr int kMaxHeight = 12;
	struct Node;
	class Iter;

	char*		alloc(size_t n);
	Node*		new_node(int height);
	const Node* find(std::string_view key, uint64_t seq, Node** prev) const;

	std::vector<std::unique_ptr<char[]>> chunks_; // arena; touched only by the writer
	char*								 free_		= nullptr;
	size_t								 free_left_ = 0;
	Node*								 head_;
	std::atomic<int>					 height_{1};
	std::atomic<size_t>					 bytes_{0};
	std::minstd_rand					 rng_{0xdecade};
};

} // namespace lsmkv
