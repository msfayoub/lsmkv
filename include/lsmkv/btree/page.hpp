#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace lsmkv::btree {

using PageId = uint32_t;
constexpr size_t kPageSize	 = 4096;
constexpr size_t kPageHeader = 28;
constexpr size_t kPageMeta	 = 12;	 // crc and LSN: maintained on write-out, never logged
constexpr size_t kMaxEntry	 = 1000; // key + value; at least 4 entries fit, so a split always helps

enum class PageType : uint8_t { kFree = 0, kLeaf = 1, kInternal = 2, kMeta = 3 };

// Slotted page (assumes a little-endian host):
//   0 crc u32 | 4 lsn u64 | 12 type u8 | 14 slots u16 | 16 cell start u16
//   20 next leaf u32 | 24 leftmost child u32 | 28 slot array (u16 offsets) ... cells
// Cell: key length u16, value length u16, key, value. In internal nodes the value is the
// child holding all keys >= the cell's key. Slots are sorted; cells grow down from the end.
class Page {
  public:
	explicit Page(uint8_t* p) : p_(p) {}

	uint64_t lsn() const { return load<uint64_t>(4); }
	void	 set_lsn(uint64_t v) { store(4, v); }
	void	 set_crc();
	bool	 crc_ok() const;

	void	 init(PageType t);
	PageType type() const { return static_cast<PageType>(p_[12]); }
	int		 count() const { return load<uint16_t>(14); }
	PageId	 next() const { return load<uint32_t>(20); }
	void	 set_next(PageId v) { store(20, v); }
	PageId	 left_child() const { return load<uint32_t>(24); }
	void	 set_left_child(PageId v) { store(24, v); }
	// Meta page only
	PageId root() const { return load<uint32_t>(28); }
	void   set_root(PageId v) { store(28, v); }
	PageId pages() const { return load<uint32_t>(32); }
	void   set_pages(PageId v) { store(32, v); }

	std::string_view key(int i) const;
	std::string_view value(int i) const;
	int				 lower_bound(std::string_view k) const;
	PageId			 child_for(std::string_view k) const;

	bool insert(int pos, std::string_view k, std::string_view v); // false if it does not fit
	void erase(int pos);
	using Cells = std::vector<std::pair<std::string, std::string>>;
	Cells cells() const;
	void  assign(const Cells& c, size_t from, size_t to); // replaces all entries

  private:
	template <typename T> T load(size_t off) const {
		T v;
		std::memcpy(&v, p_ + off, sizeof v);
		return v;
	}
	template <typename T> void store(size_t off, T v) { std::memcpy(p_ + off, &v, sizeof v); }
	size_t slot(int i) const { return load<uint16_t>(kPageHeader + 2 * static_cast<size_t>(i)); }

	uint8_t* p_;
};

} // namespace lsmkv::btree
