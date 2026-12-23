#include "lsmkv/btree/btree_db.hpp"

#include "lsmkv/coding.hpp"
#include "lsmkv/wal.hpp"

#include <algorithm>

// Log records:
//   update:     type, txn, prev, undo info, page changes
//   clr:        type, txn, prev, next LSN to undo, page changes
//   commit/end: type, txn, prev
//   checkpoint: type, 0, 0, next txn, open transactions, dirty page table
//
// One record holds the changes to every page an operation touched, so a split that modifies
// several pages is atomic: after redo the tree is always well formed. Undo is logical (put
// the old value back through the tree), because a later split by another transaction may have
// moved the key to a different page.
//
// The first change to a clean page logs the whole page. Redo therefore never depends on the
// copy on disk, which may be torn by the crash.

namespace lsmkv {
using namespace btree;

struct BTreeDB::Undo {
	std::string				   key;
	std::optional<std::string> old;

	std::string encode() const {
		std::string s;
		put_string(&s, key);
		s.push_back(old ? 1 : 0);
		put_string(&s, old ? *old : "");
		return s;
	}
	static Undo decode(std::string_view* in) {
		Undo			 u;
		std::string_view k, v;
		uint8_t			 has = 0;
		if (!get_string(in, &k) || !get_fixed(in, &has) || !get_string(in, &v))
			throw Failure{Status::corruption("bad undo information")};
		u.key.assign(k);
		if (has != 0)
			u.old.emplace(v);
		return u;
	}
};

// Pages modified by one operation, with their previous content.
class BTreeDB::PageSet {
  public:
	explicit PageSet(BufferPool& p) : pool_(p) {}
	PageSet(const PageSet&)			   = delete;
	PageSet& operator=(const PageSet&) = delete;
	~PageSet() {
		for (auto& [_, e] : pages_)
			pool_.unpin(*e.frame);
	}

	Page edit(PageId id) { return get(id, BufferPool::Mode::kRead); }

	Page create(PageType t) {
		Page   meta = edit(0);
		PageId id	= meta.pages();
		meta.set_pages(id + 1);
		Page p = get(id, BufferPool::Mode::kCreate);
		p.init(t);
		last_created = id;
		return p;
	}
	Page create_meta() {
		Page p = get(0, BufferPool::Mode::kCreate);
		p.init(PageType::kMeta);
		p.set_pages(1);
		return p;
	}
	PageId last_created = 0;

	// [pages u16] then per page: [id u32][full u8][ranges u16] and per range [off][len][bytes]
	std::string encode() const {
		std::string out;
		put_fixed(&out, static_cast<uint16_t>(pages_.size()));
		for (const auto& [id, e] : pages_) {
			static const std::string zeros(kPageSize, '\0');
			const bool				 full = !e.frame->dirty;
			const char*				 now  = reinterpret_cast<const char*>(e.frame->data.get());
			const char*				 old  = full ? zeros.data() : e.before.data();
			put_fixed(&out, id);
			out.push_back(full ? 1 : 0);
			const size_t count_at = out.size();
			uint16_t	 ranges	  = 0;
			put_fixed(&out, ranges);
			for (size_t i = kPageMeta; i < kPageSize;) {
				if (now[i] == old[i]) {
					++i;
					continue;
				}
				size_t end = i + 1; // extend over gaps shorter than a range header
				for (size_t j = end; j < kPageSize && j < end + 4; ++j)
					if (now[j] != old[j])
						end = j + 1;
				put_fixed(&out, static_cast<uint16_t>(i));
				put_fixed(&out, static_cast<uint16_t>(end - i));
				out.append(now + i, end - i);
				++ranges;
				i = end;
			}
			out[count_at]	  = static_cast<char>(ranges & 0xff);
			out[count_at + 1] = static_cast<char>(ranges >> 8);
		}
		return out;
	}

	void logged(Lsn lsn) {
		for (auto& [_, e] : pages_) {
			e.frame->page().set_lsn(lsn);
			if (!e.frame->dirty) {
				e.frame->dirty	 = true;
				e.frame->rec_lsn = lsn;
			}
		}
	}

  private:
	struct Entry {
		Frame*		frame;
		std::string before;
	};
	Page get(PageId id, BufferPool::Mode m) {
		auto it = pages_.find(id);
		if (it == pages_.end()) {
			Frame& f = pool_.fetch(id, m);
			it		 = pages_.emplace(id, Entry{&f, {reinterpret_cast<char*>(f.data.get()), kPageSize}}).first;
		}
		return it->second.frame->page();
	}
	BufferPool&				pool_;
	std::map<PageId, Entry> pages_;
};

namespace {
struct Header {
	uint8_t	 type = 0;
	uint64_t txn = 0, prev = 0;
};
Header read_header(std::string_view* in) {
	Header h;
	if (!get_fixed(in, &h.type) || !get_fixed(in, &h.txn) || !get_fixed(in, &h.prev))
		throw Failure{Status::corruption("bad log record header")};
	return h;
}

// Calls fn(page id, full, visit) per page; visit(apply) calls apply(offset, bytes) per range.
template <typename F> void for_each_page(std::string_view in, F fn) {
	const Failure bad{Status::corruption("bad page changes in log")};
	uint16_t	  n = 0;
	if (!get_fixed(&in, &n))
		throw bad;
	while (n-- > 0) {
		PageId	 id	  = 0;
		uint8_t	 full = 0;
		uint16_t ranges = 0;
		if (!get_fixed(&in, &id) || !get_fixed(&in, &full) || !get_fixed(&in, &ranges))
			throw bad;
		std::vector<std::pair<uint16_t, std::string_view>> parts(ranges);
		for (auto& [off, bytes] : parts) {
			uint16_t len = 0;
			if (!get_fixed(&in, &off) || !get_fixed(&in, &len) || in.size() < len || size_t{off} + len > kPageSize)
				throw bad;
			bytes = in.substr(0, len);
			in.remove_prefix(len);
		}
		fn(id, full != 0, parts);
	}
}
} // namespace

// ---- Tree ----

std::vector<PageId> BTreeDB::path_to(std::string_view key) {
	Frame& meta = pool_->fetch(0);
	PageId id	= meta.page().root();
	pool_->unpin(meta);
	std::vector<PageId> path;
	while (true) {
		path.push_back(id);
		Frame& f = pool_->fetch(id);
		if (f.page().type() == PageType::kLeaf) {
			pool_->unpin(f);
			return path;
		}
		id = f.page().child_for(key);
		pool_->unpin(f);
	}
}

std::optional<std::string> BTreeDB::tree_get(std::string_view key) {
	Frame&					   f = pool_->fetch(path_to(key).back());
	Page					   p = f.page();
	int						   i = p.lower_bound(key);
	std::optional<std::string> v;
	if (i < p.count() && p.key(i) == key)
		v.emplace(p.value(i));
	pool_->unpin(f);
	return v;
}

std::optional<std::string> BTreeDB::tree_put(PageSet& pages, std::string_view key, std::string_view value) {
	auto					   path = path_to(key);
	Page					   leaf = pages.edit(path.back());
	int						   i	= leaf.lower_bound(key);
	std::optional<std::string> old;
	if (i < leaf.count() && leaf.key(i) == key) {
		old.emplace(leaf.value(i));
		leaf.erase(i);
	}
	insert_into(pages, std::move(path), key, value);
	return old;
}

// Leaves are never merged, so heavily deleted trees keep their size; empty leaves are reused
// when keys in their range come back.
std::optional<std::string> BTreeDB::tree_del(PageSet& pages, std::string_view key) {
	Page leaf = pages.edit(path_to(key).back());
	int	 i	  = leaf.lower_bound(key);
	if (i == leaf.count() || leaf.key(i) != key)
		return std::nullopt;
	std::string old(leaf.value(i));
	leaf.erase(i);
	return old;
}

void BTreeDB::insert_into(PageSet& pages, std::vector<PageId> path, std::string_view key, std::string_view value) {
	const PageId id	  = path.back();
	Page		 node = pages.edit(id);
	const int	 pos  = node.lower_bound(key);
	if (node.insert(pos, key, value))
		return;

	// Split: distribute the old cells and the new one over this page and a new right sibling.
	const bool	leaf  = node.type() == PageType::kLeaf;
	Page::Cells cells = node.cells();
	cells.emplace(cells.begin() + pos, key, value);
	size_t mid = 1;
	if (leaf && node.next() == 0 && static_cast<size_t>(pos) + 1 == cells.size()) {
		mid = cells.size() - 1; // ascending inserts: leave a full page behind, not a half-full one
	} else {
		size_t total = 0, left = 0;
		for (auto& [k, v] : cells)
			total += k.size() + v.size() + 6;
		for (mid = 0; left < total / 2; ++mid)
			left += cells[mid].first.size() + cells[mid].second.size() + 6;
		mid = std::clamp<size_t>(mid, 1, cells.size() - 2);
	}
	Page		 right	  = pages.create(node.type());
	const PageId right_id = pages.last_created;
	std::string	 sep	  = cells[mid].first;
	if (leaf) {
		right.set_next(node.next());
		node.set_next(right_id);
		right.assign(cells, mid, cells.size());
	} else { // the middle key moves up; its child becomes the right node's leftmost child
		PageId child;
		std::memcpy(&child, cells[mid].second.data(), sizeof child);
		right.set_left_child(child);
		right.assign(cells, mid + 1, cells.size());
	}
	node.assign(cells, 0, mid);

	const std::string child(reinterpret_cast<const char*>(&right_id), sizeof right_id);
	path.pop_back();
	if (!path.empty())
		return insert_into(pages, std::move(path), sep, child);
	Page root = pages.create(PageType::kInternal);
	root.set_left_child(id);
	root.insert(0, sep, child);
	pages.edit(0).set_root(pages.last_created);
}

// ---- Logging and transactions ----

Lsn BTreeDB::log_change(RecordType type, TxnId t, Lsn prev, std::string_view info, PageSet& pages) {
	std::string r(1, static_cast<char>(type));
	put_fixed(&r, t);
	put_fixed(&r, prev);
	r.append(info);
	r.append(pages.encode());
	Lsn lsn = log_.append(r);
	pages.logged(lsn);
	return lsn;
}

template <typename F> Status BTreeDB::guarded(F f) {
	std::lock_guard<std::mutex> l(mu_);
	if (!error_.is_ok())
		return error_;
	try {
		return f();
	} catch (const Failure& e) {
		// A page may have been changed without being logged. Refuse everything until reopened;
		// recovery then rebuilds a consistent state from disk.
		return error_ = e.status;
	}
}

BTreeDB::TxnId BTreeDB::begin() {
	std::lock_guard<std::mutex> l(mu_);
	txns_[next_txn_];
	return next_txn_++;
}

Status BTreeDB::lock_key(TxnId t, std::string_view key) {
	auto txn = txns_.find(t);
	if (txn == txns_.end())
		return Status::invalid_argument("no such transaction");
	auto it = locks_.find(key);
	if (it == locks_.end()) {
		locks_.emplace(key, t);
		txn->second.keys.emplace(key);
	} else if (it->second != t) {
		return Status::busy("key is locked by another transaction");
	}
	return Status::ok();
}

Status BTreeDB::update(TxnId t, std::string_view key, const std::string_view* value) {
	if (key.size() + (value ? value->size() : 0) > kMaxEntry)
		return Status::invalid_argument("key and value together exceed 1000 bytes");
	if (Status s = lock_key(t, key); !s.is_ok())
		return s;
	PageSet pages(*pool_);
	Undo	u{std::string(key), value ? tree_put(pages, key, *value) : tree_del(pages, key)};
	if (!value && !u.old)
		return Status::ok(); // nothing deleted, nothing to log
	Txn& txn = txns_.at(t);
	txn.last = log_change(RecordType::kUpdate, t, txn.last, u.encode(), pages);
	if (txn.first == 0)
		txn.first = txn.last;
	return Status::ok();
}

Status BTreeDB::put(TxnId t, std::string_view key, std::string_view value) {
	return guarded([&] { return update(t, key, &value); });
}
Status BTreeDB::del(TxnId t, std::string_view key) {
	return guarded([&] { return update(t, key, nullptr); });
}
Status BTreeDB::get(TxnId t, std::string_view key, std::string* value) {
	return guarded([&] {
		if (Status s = lock_key(t, key); !s.is_ok())
			return s;
		auto v = tree_get(key);
		if (!v)
			return Status::not_found();
		*value = std::move(*v);
		return Status::ok();
	});
}

void BTreeDB::end_txn(TxnId t) {
	for (const auto& k : txns_.at(t).keys)
		locks_.erase(locks_.find(k));
	txns_.erase(t);
}

Status BTreeDB::commit(TxnId t, WriteOptions o) {
	return guarded([&] {
		auto it = txns_.find(t);
		if (it == txns_.end())
			return Status::invalid_argument("no such transaction");
		if (it->second.last != 0) {
			std::string r(1, static_cast<char>(RecordType::kCommit));
			put_fixed(&r, t);
			put_fixed(&r, it->second.last);
			Lsn lsn = log_.append(r); // the transaction commits when this record is durable
			if (o.sync)
				log_.flush(lsn);
			else
				log_.write_out();
		} else if (o.sync) {
			log_.flush_all(); // everything committed before a synced commit must be durable
		}
		end_txn(t);
		if (log_.end() - last_checkpoint_ > opt_.checkpoint_bytes)
			do_checkpoint();
		return Status::ok();
	});
}

Status BTreeDB::abort(TxnId t) {
	return guarded([&] {
		auto it = txns_.find(t);
		if (it == txns_.end())
			return Status::invalid_argument("no such transaction");
		if (it->second.last != 0)
			roll_back({{t, it->second.last}});
		end_txn(t);
		return Status::ok();
	});
}

// Undoes the given transactions, newest record first across all of them. Each step logs a
// compensation record (CLR) pointing to the next record to undo. CLRs are redone but never
// undone, so a crash during rollback resumes instead of undoing something twice.
void BTreeDB::roll_back(std::map<TxnId, Lsn> next) {
	std::map<TxnId, Lsn> last = next;
	while (!next.empty()) {
		auto  it = std::max_element(next.begin(), next.end(), [](auto& a, auto& b) { return a.second < b.second; });
		TxnId t	 = it->first;
		if (it->second == 0) { // completely undone
			std::string r(1, static_cast<char>(RecordType::kEnd));
			put_fixed(&r, t);
			put_fixed(&r, last[t]);
			log_.append(r);
			next.erase(it);
			continue;
		}
		std::string		 rec = log_.read(it->second);
		std::string_view in(rec);
		Header			 h = read_header(&in);
		if (h.type == static_cast<uint8_t>(RecordType::kClr)) {
			if (!get_fixed(&in, &it->second))
				throw Failure{Status::corruption("bad CLR")};
			continue;
		}
		Undo	u = Undo::decode(&in);
		PageSet pages(*pool_);
		if (u.old)
			tree_put(pages, u.key, *u.old);
		else
			tree_del(pages, u.key);
		std::string undo_next;
		put_fixed(&undo_next, h.prev);
		last[t] = log_change(RecordType::kClr, t, last[t], undo_next, pages);
		if (auto txn = txns_.find(t); txn != txns_.end())
			txn->second.last = last[t];
		it->second = h.prev;
		++info_.undone;
	}
}

// ---- Checkpoint and recovery ----

Status BTreeDB::checkpoint() {
	return guarded([&] {
		do_checkpoint();
		return Status::ok();
	});
}

void BTreeDB::do_checkpoint() {
	// Fuzzy: transactions stay open and recently dirtied pages stay in memory. Only pages
	// dirty since before the previous checkpoint are written, which bounds the log.
	pool_->write_older_than(last_checkpoint_);
	// Pages missing from the dirty page table are assumed to be on disk, so sync first.
	pool_->sync();
	const auto	dirty = pool_->dirty_pages();
	std::string r(1, static_cast<char>(RecordType::kCheckpoint));
	put_fixed<uint64_t>(&r, 0), put_fixed<uint64_t>(&r, 0), put_fixed(&r, next_txn_);
	Lsn		 keep = log_.end();
	uint32_t open = 0;
	for (auto& [_, t] : txns_)
		open += t.last != 0;
	put_fixed(&r, open);
	for (auto& [id, t] : txns_)
		if (t.last != 0) {
			put_fixed(&r, id), put_fixed(&r, t.last);
			keep = std::min(keep, t.first);
		}
	put_fixed(&r, static_cast<uint32_t>(dirty.size()));
	for (auto& [id, rec] : dirty) {
		put_fixed(&r, id), put_fixed(&r, rec);
		keep = std::min(keep, rec);
	}
	const Lsn lsn = log_.append(r);
	log_.flush(lsn);
	std::string master;
	put_fixed(&master, lsn);
	check(atomic_write(env_, dir_, "MASTER", wal_encode(master)));
	last_checkpoint_ = lsn;
	log_.drop_before(keep); // needed neither for redo nor for undo
}

Status BTreeDB::open(const std::string& dir, std::unique_ptr<BTreeDB>* db, Env& env, const BTreeOptions& o) {
	std::unique_ptr<BTreeDB> d(new BTreeDB(dir, env, o));
	if (Status s = env.create_dir(dir); !s.is_ok())
		return s;
	if (Status s = env.lock(dir + "/LOCK", &d->lock_); !s.is_ok())
		return s;
	Status s = d->guarded([&] {
		d->recover();
		return Status::ok();
	});
	if (s.is_ok())
		*db = std::move(d);
	return s;
}

void BTreeDB::recover() {
	check(env_.open_random(dir_ + "/data", &file_));
	pool_ = std::make_unique<BufferPool>(*file_, log_, opt_.pool_pages);

	Lsn checkpoint_lsn = 0;
	if (env_.file_exists(dir_ + "/MASTER")) {
		std::string m;
		check(env_.read_file(dir_ + "/MASTER", &m));
		wal_replay(m, [&](std::string_view p) { return get_fixed(&p, &checkpoint_lsn); });
		if (checkpoint_lsn == 0)
			throw Failure{Status::corruption("bad MASTER file")};
	}

	// 1. Analysis: from the checkpoint on, find the open transactions and the pages that may be
	//    out of date on disk, each with the first record that may be missing there.
	std::map<TxnId, Lsn>  open;
	std::map<PageId, Lsn> dirty;
	log_.open(std::max<Lsn>(checkpoint_lsn, 1), [&](Lsn lsn, std::string_view in) {
		++info_.analyzed;
		Header h = read_header(&in);
		switch (static_cast<RecordType>(h.type)) {
		case RecordType::kCheckpoint: {
			if (lsn != checkpoint_lsn)
				break; // finished writing, but the master record does not point to it
			uint32_t n	= 0;
			bool	 ok = get_fixed(&in, &next_txn_) && get_fixed(&in, &n);
			for (uint64_t id = 0, last = 0; ok && n > 0; --n) {
				ok		 = get_fixed(&in, &id) && get_fixed(&in, &last);
				open[id] = last;
			}
			ok = ok && get_fixed(&in, &n);
			for (; ok && n > 0; --n) {
				PageId id  = 0;
				Lsn	   rec = 0;
				ok		   = get_fixed(&in, &id) && get_fixed(&in, &rec);
				dirty[id]  = rec;
			}
			if (!ok)
				throw Failure{Status::corruption("bad checkpoint record")};
			break;
		}
		case RecordType::kUpdate:
			Undo::decode(&in);
			[[fallthrough]];
		case RecordType::kClr: {
			if (h.type == static_cast<uint8_t>(RecordType::kClr))
				in.remove_prefix(8);
			open[h.txn] = lsn;
			next_txn_	= std::max(next_txn_, h.txn + 1);
			for_each_page(in, [&, l = lsn](PageId id, bool, auto&) { dirty.emplace(id, l); });
			break;
		}
		case RecordType::kCommit:
		case RecordType::kEnd:
			open.erase(h.txn);
			break;
		default:
			throw Failure{Status::corruption("unknown log record type")};
		}
	});
	info_.bytes_dropped = log_.bytes_dropped();

	if (log_.end() == 1) { // new database
		PageSet pages(*pool_);
		pages.create_meta();
		pages.create(PageType::kLeaf);
		pages.edit(0).set_root(pages.last_created);
		log_change(RecordType::kClr, 0, 0, std::string(8, '\0'), pages);
		std::string r(1, static_cast<char>(RecordType::kEnd));
		put_fixed<uint64_t>(&r, 0), put_fixed<uint64_t>(&r, 0);
		log_.append(r);
	} else {
		// 2. Redo: repeat history, including the changes of transactions that will be undone.
		Lsn from = log_.end();
		for (auto& [_, rec] : dirty)
			from = std::min(from, rec);
		log_.scan(from, [&](Lsn lsn, std::string_view in) {
			Header h = read_header(&in);
			if (h.type == static_cast<uint8_t>(RecordType::kUpdate))
				Undo::decode(&in);
			else if (h.type == static_cast<uint8_t>(RecordType::kClr))
				in.remove_prefix(8);
			else
				return;
			redo(lsn, in, dirty);
		});
		// 3. Undo: roll back everything that did not commit.
		info_.losers = open.size();
		roll_back(std::move(open));
	}
	log_.flush_all();
	last_checkpoint_ = log_.end(); // write all pages, so the next recovery starts from here
	do_checkpoint();
}

void BTreeDB::redo(Lsn lsn, std::string_view deltas, const std::map<PageId, Lsn>& dirty) {
	for_each_page(deltas, [&](PageId id, bool full, auto& ranges) {
		auto d = dirty.find(id);
		if (d == dirty.end() || lsn < d->second)
			return; // on disk already
		Frame& f = pool_->fetch(id, BufferPool::Mode::kRecover);
		Page   p = f.page();
		if (p.lsn() >= lsn) {
			++info_.skipped;
		} else {
			if (p.lsn() == 0 && !full) {
				pool_->unpin(f);
				throw Failure{Status::corruption("page " + std::to_string(id) + " cannot be rebuilt")};
			}
			if (full)
				std::memset(f.data.get(), 0, kPageSize);
			for (auto& [off, bytes] : ranges)
				std::copy(bytes.begin(), bytes.end(), f.data.get() + off);
			p.set_lsn(lsn);
			if (!f.dirty) {
				f.dirty	  = true;
				f.rec_lsn = d->second; // the full image is there, not at this record
			}
			++info_.redone;
		}
		pool_->unpin(f);
	});
}

// ---- KVStore interface ----

Status BTreeDB::write(const WriteBatch& batch, WriteOptions o) {
	if (batch.ops().empty())
		return Status::invalid_argument("empty batch");
	const TxnId t = begin();
	for (const auto& op : batch.ops()) {
		Status s = op.type == ValueType::kPut ? put(t, op.key, op.value) : del(t, op.key);
		if (!s.is_ok()) {
			(void)abort(t);
			return s;
		}
	}
	return commit(t, o);
}

Status BTreeDB::get(std::string_view key, std::string* value) {
	return guarded([&] {
		if (locks_.find(key) != locks_.end())
			return Status::busy("key is locked by an open transaction");
		auto v = tree_get(key);
		if (!v)
			return Status::not_found();
		*value = std::move(*v);
		return Status::ok();
	});
}

Status BTreeDB::scan(std::string_view lo, std::string_view hi, const ScanFn& fn) {
	return guarded([&] {
		if (auto it = locks_.lower_bound(lo); it != locks_.end() && it->first < hi)
			return Status::busy("range is locked by an open transaction");
		PageId id = path_to(lo).back();
		for (bool first = true; id != 0; first = false) {
			Frame& f	= pool_->fetch(id);
			Page   p	= f.page();
			bool   done = false;
			for (int i = first ? p.lower_bound(lo) : 0; !done && i < p.count(); ++i)
				done = p.key(i) >= hi || !fn(p.key(i), p.value(i));
			id = done ? 0 : p.next();
			pool_->unpin(f);
		}
		return Status::ok();
	});
}

Status BTreeDB::verify() {
	return guarded([&] {
		Frame&		 meta  = pool_->fetch(0);
		const PageId root  = meta.page().root();
		const PageId pages = meta.page().pages();
		pool_->unpin(meta);
		std::vector<PageId> leaves;
		std::set<PageId>	seen{0};
		size_t				leaf_depth = 0;
		const Failure		bad{Status::corruption("B+ tree invariant violated")};

		std::function<void(PageId, std::string, std::optional<std::string>, size_t)> visit =
			[&](PageId id, std::string lo, std::optional<std::string> hi, size_t depth) {
				if (id >= pages || !seen.insert(id).second)
					throw bad;
				Frame& f	= pool_->fetch(id);
				Page   p	= f.page();
				auto   c	= p.cells();
				auto   type = p.type();
				PageId left = p.left_child();
				pool_->unpin(f);
				for (size_t i = 0; i < c.size(); ++i)
					if (c[i].first < lo || (hi && c[i].first >= *hi) || (i > 0 && c[i - 1].first >= c[i].first))
						throw bad;
				if (type == PageType::kLeaf) {
					if (leaf_depth == 0)
						leaf_depth = depth;
					if (depth != leaf_depth)
						throw bad;
					leaves.push_back(id);
					return;
				}
				if (type != PageType::kInternal || c.empty())
					throw bad;
				visit(left, lo, c[0].first, depth + 1);
				for (size_t i = 0; i < c.size(); ++i) {
					PageId child;
					std::memcpy(&child, c[i].second.data(), sizeof child);
					visit(child, c[i].first, i + 1 < c.size() ? std::optional(c[i + 1].first) : hi, depth + 1);
				}
			};
		visit(root, "", std::nullopt, 1);
		if (seen.size() != pages)
			throw bad; // lost page
		for (size_t i = 0; i < leaves.size(); ++i) {
			Frame& f	= pool_->fetch(leaves[i]);
			PageId next = f.page().next();
			pool_->unpin(f);
			if (next != (i + 1 < leaves.size() ? leaves[i + 1] : 0))
				throw bad;
		}
		return Status::ok();
	});
}

} // namespace lsmkv
