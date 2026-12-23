#include "lsmkv/btree/page.hpp"

#include "lsmkv/crc32c.hpp"

namespace lsmkv::btree {

void Page::set_crc() {
	store(0, crc32c({reinterpret_cast<const char*>(p_) + 4, kPageSize - 4}));
}
bool Page::crc_ok() const {
	return load<uint32_t>(0) == crc32c({reinterpret_cast<const char*>(p_) + 4, kPageSize - 4});
}

void Page::init(PageType t) {
	std::memset(p_ + kPageMeta, 0, kPageSize - kPageMeta);
	p_[12] = static_cast<uint8_t>(t);
	store(16, static_cast<uint16_t>(kPageSize));
}

std::string_view Page::key(int i) const {
	size_t o = slot(i);
	return {reinterpret_cast<const char*>(p_) + o + 4, load<uint16_t>(o)};
}
std::string_view Page::value(int i) const {
	size_t o = slot(i);
	return {reinterpret_cast<const char*>(p_) + o + 4 + load<uint16_t>(o), load<uint16_t>(o + 2)};
}

int Page::lower_bound(std::string_view k) const {
	int lo = 0, hi = count();
	while (lo < hi) {
		int mid = (lo + hi) / 2;
		if (key(mid) < k)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

PageId Page::child_for(std::string_view k) const {
	int i = lower_bound(k); // last separator <= k
	if (i == count() || key(i) != k)
		--i;
	if (i < 0)
		return left_child();
	PageId c;
	std::memcpy(&c, value(i).data(), sizeof c);
	return c;
}

bool Page::insert(int pos, std::string_view k, std::string_view v) {
	const size_t n = static_cast<size_t>(count()), size = 4 + k.size() + v.size();
	const size_t slots_end = kPageHeader + 2 * n;
	size_t		 start	   = load<uint16_t>(16);
	if (start - slots_end < size + 2) {
		size_t used = 0;
		for (int i = 0; i < count(); ++i)
			used += 4 + key(i).size() + value(i).size();
		if (kPageSize - slots_end - used < size + 2)
			return false;
		assign(cells(), 0, n); // reclaim the space of erased cells
		start = load<uint16_t>(16);
	}
	start -= size;
	store(start, static_cast<uint16_t>(k.size()));
	store(start + 2, static_cast<uint16_t>(v.size()));
	std::copy(k.begin(), k.end(), p_ + start + 4);
	std::copy(v.begin(), v.end(), p_ + start + 4 + k.size());
	uint8_t* s = p_ + kPageHeader + 2 * pos;
	std::memmove(s + 2, s, 2 * (n - static_cast<size_t>(pos)));
	store(kPageHeader + 2 * static_cast<size_t>(pos), static_cast<uint16_t>(start));
	store(14, static_cast<uint16_t>(n + 1));
	store(16, static_cast<uint16_t>(start));
	return true;
}

void Page::erase(int pos) {
	uint8_t* s = p_ + kPageHeader + 2 * pos;
	std::memmove(s, s + 2, 2 * static_cast<size_t>(count() - pos - 1));
	store(14, static_cast<uint16_t>(count() - 1));
}

Page::Cells Page::cells() const {
	Cells c;
	for (int i = 0; i < count(); ++i)
		c.emplace_back(key(i), value(i));
	return c;
}

void Page::assign(const Cells& c, size_t from, size_t to) {
	const PageId nx = next(), left = left_child();
	init(type());
	set_next(nx);
	set_left_child(left);
	for (size_t i = from; i < to; ++i)
		insert(static_cast<int>(i - from), c[i].first, c[i].second);
}

} // namespace lsmkv::btree
