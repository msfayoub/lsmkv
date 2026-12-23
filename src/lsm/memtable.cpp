#include "lsmkv/memtable.hpp"

#include <algorithm>
#include <cstring>
#include <new>

namespace lsmkv {

struct MemTable::Node {
	std::string_view key, value; // point into the arena
	uint64_t		 seq  = 0;
	ValueType		 type = ValueType::kPut;

	// The array of successors, one per level, sits directly behind the node.
	std::atomic<Node*>*		  next() { return reinterpret_cast<std::atomic<Node*>*>(this + 1); }
	const std::atomic<Node*>* next() const {
		return reinterpret_cast<const std::atomic<Node*>*>(this + 1);
	}
	const Node* succ(int level) const { return next()[level].load(std::memory_order_acquire); }
};

char* MemTable::alloc(size_t n) {
	n = (n + 7) & ~size_t{7};
	if (n > free_left_) {
		size_t chunk = std::max<size_t>(n, 64 << 10);
		chunks_.push_back(std::make_unique<char[]>(chunk));
		free_	   = chunks_.back().get();
		free_left_ = chunk;
	}
	char* p = free_;
	free_ += n;
	free_left_ -= n;
	return p;
}

MemTable::Node* MemTable::new_node(int height) {
	const size_t n	  = sizeof(Node) + static_cast<size_t>(height) * sizeof(std::atomic<Node*>);
	Node*		 node = new (alloc(n)) Node;
	for (int i = 0; i < height; ++i)
		new (node->next() + i) std::atomic<Node*>(nullptr);
	return node;
}

MemTable::MemTable() : head_(new_node(kMaxHeight)) {
}

const MemTable::Node* MemTable::find(std::string_view key, uint64_t seq, Node** prev) const {
	// Invariant: x precedes (key, seq). Move right while that holds, then go down a level.
	const Node* x = head_;
	for (int level = height_.load(std::memory_order_relaxed) - 1;; --level) {
		const Node* n = x->succ(level);
		while (n != nullptr && before(n->key, n->seq, key, seq)) {
			x = n;
			n = x->succ(level);
		}
		if (prev != nullptr)
			prev[level] = const_cast<Node*>(x);
		// Return the n that was compared. Loading x->succ(0) again could yield a node inserted
		// in the meantime that precedes (key, seq), i.e. a version newer than the snapshot.
		if (level == 0)
			return n;
	}
}

void MemTable::add(uint64_t seq, ValueType type, std::string_view key, std::string_view value) {
	Node* prev[kMaxHeight];
	std::fill(prev, prev + kMaxHeight, head_);
	find(key, seq, prev);

	int h = 1;
	while (h < kMaxHeight && (rng_() >> 8) % 4 == 0) // the low bits of minstd are weak
		++h;
	if (h > height_.load(std::memory_order_relaxed))
		height_.store(h, std::memory_order_relaxed); // a reader seeing this early finds nullptr

	char* data = alloc(key.size() + value.size());
	std::copy(key.begin(), key.end(), data);
	std::copy(value.begin(), value.end(), data + key.size());
	Node* n	 = new_node(h);
	n->key	 = {data, key.size()};
	n->value = {data + key.size(), value.size()};
	n->seq	 = seq;
	n->type	 = type;
	for (int l = 0; l < h; ++l) {
		n->next()[l].store(prev[l]->next()[l].load(std::memory_order_relaxed), std::memory_order_relaxed);
		prev[l]->next()[l].store(n, std::memory_order_release);
	}
	bytes_.fetch_add(sizeof(Node) + 8 * static_cast<size_t>(h) + key.size() + value.size(),
					 std::memory_order_relaxed);
}

Lookup MemTable::get(std::string_view key, uint64_t snapshot, std::string* value) const {
	const Node* n = find(key, snapshot, nullptr);
	if (n == nullptr || n->key != key)
		return Lookup::kAbsent;
	if (n->type == ValueType::kDelete)
		return Lookup::kDeleted;
	value->assign(n->value);
	return Lookup::kFound;
}

class MemTable::Iter : public Iterator {
  public:
	explicit Iter(const MemTable& m) : m_(m) {}
	bool			 valid() const override { return n_ != nullptr; }
	void			 seek_to_first() override { n_ = m_.head_->succ(0); }
	void			 seek(std::string_view k, uint64_t s) override { n_ = m_.find(k, s, nullptr); }
	void			 next() override { n_ = n_->succ(0); }
	std::string_view key() const override { return n_->key; }
	uint64_t		 seq() const override { return n_->seq; }
	ValueType		 type() const override { return n_->type; }
	std::string_view value() const override { return n_->value; }

  private:
	const MemTable& m_;
	const Node*		n_ = nullptr;
};

std::unique_ptr<Iterator> MemTable::iterator() const {
	return std::make_unique<Iter>(*this);
}

} // namespace lsmkv
