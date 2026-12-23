#include "lsmkv/db.hpp"

#include "lsmkv/wal.hpp"

#include <algorithm>
#include <cstdio>
#include <limits>

namespace lsmkv {

Status DB::open(const std::string& dir, std::unique_ptr<DB>* db, Env& env, const Options& o) {
	std::unique_ptr<DB> d(new DB(dir, env, o));
	if (Status s = env.create_dir(dir); !s.is_ok())
		return s;
	if (Status s = env.lock(dir + "/LOCK", &d->lock_); !s.is_ok())
		return s;
	if (Status s = d->recover(); !s.is_ok())
		return s;
	if (o.background)
		d->thread_ = std::thread([p = d.get()] { p->background_loop(); });
	*db = std::move(d);
	return Status::ok();
}

DB::~DB() {
	{
		Lock l(mu_);
		stop_ = true;
		work_cv_.notify_all();
	}
	if (thread_.joinable())
		thread_.join();
}

std::string DB::path(uint64_t number, const char* ext) const {
	char buf[32];
	std::snprintf(buf, sizeof buf, "/%08llu.%s", static_cast<unsigned long long>(number), ext);
	return dir_ + buf;
}

// ---- Recovery ----

Status DB::recover() {
	std::vector<std::string> names;
	if (Status s = env_.list_dir(dir_, &names); !s.is_ok())
		return s;
	std::vector<uint64_t> logs, tables;
	for (const auto& n : names) {
		if (n == "wal.log")
			return Status::invalid_argument(dir_ + " was created by an early version of lsmkv; use a new directory");
		char			   ext[4] = {};
		unsigned long long num	  = 0;
		if (std::sscanf(n.c_str(), "%llu.%3s", &num, ext) != 2)
			continue;
		if (n.size() > 4 && n.substr(n.size() - 4) == ".wal")
			logs.push_back(num);
		if (n.size() > 4 && n.substr(n.size() - 4) == ".sst")
			tables.push_back(num);
	}
	std::sort(logs.begin(), logs.end());

	Manifest m;
	if (env_.file_exists(dir_ + "/MANIFEST")) {
		std::string data;
		if (Status s = env_.read_file(dir_ + "/MANIFEST", &data); !s.is_ok())
			return s;
		if (Status s = Manifest::decode(data, &m); !s.is_ok())
			return s;
	} else if (!tables.empty()) {
		// The manifest is written before the first table, so it was lost some other way.
		// Starting empty would delete the user's data.
		return Status::corruption("tables exist but MANIFEST is missing in " + dir_);
	}

	auto			   v = std::make_shared<Version>();
	std::set<uint64_t> live;
	for (auto& f : m.files) {
		FileRef r;
		if (Status s = open_table(f.number, f.size, f.smallest, f.largest, &r); !s.is_ok())
			return s;
		v->levels[f.level].push_back(std::move(r));
		live.insert(f.number);
	}
	next_file_ = m.next_file;
	for (const auto& list : {logs, tables})
		for (uint64_t n : list)
			next_file_ = std::max(next_file_, n + 1);

	// Replay the logs that were not flushed yet, in order, up to the first bad record.
	last_seq_ = m.flushed_seq;
	mem_	  = std::make_shared<MemTable>();
	auto flush_mem = [&]() -> Status {
		FileRef r;
		if (Status s = build_table(*mem_, next_file_++, &r); !s.is_ok())
			return s;
		v->levels[0].insert(v->levels[0].begin(), std::move(r));
		mem_ = std::make_shared<MemTable>();
		return Status::ok();
	};
	bool intact = true;
	for (uint64_t n : logs) {
		if (n < m.log_number)
			continue;
		std::string log;
		if (Status s = env_.read_file(path(n, "wal"), &log); !s.is_ok())
			return s;
		Status flush_status;
		size_t valid = 0;
		if (intact)
			valid = wal_replay(log, [&](std::string_view payload) {
				uint64_t   first = 0;
				WriteBatch batch;
				if (!WriteBatch::decode(payload, &first, &batch).is_ok() || first != last_seq_ + 1)
					return false;
				for (const auto& op : batch.ops())
					mem_->add(++last_seq_, op.type, op.key, op.value);
				++recovery_.records;
				if (mem_->bytes() >= opt_.memtable_bytes)
					flush_status = flush_mem();
				return flush_status.is_ok();
			});
		if (!flush_status.is_ok())
			return flush_status;
		recovery_.bytes_dropped += log.size() - valid;
		intact = intact && valid == log.size();
	}
	if (!mem_->empty())
		if (Status s = flush_mem(); !s.is_ok())
			return s;

	// Start a fresh log. The manifest switches to the new tables and the new log in one atomic
	// step, so a crash during recovery just repeats it. Old logs are never appended to, which
	// means nothing can end up hidden behind a torn record.
	wal_number_ = next_file_++;
	if (Status s = new_log(wal_number_, &wal_); !s.is_ok())
		return s;
	current_ = std::make_shared<Version>();
	Lock l(mu_);
	if (Status s = install(l, v, wal_number_, last_seq_); !s.is_ok())
		return s;

	// Safe only now: remove everything the durable manifest does not mention.
	for (uint64_t n : logs)
		if (Status s = env_.remove(path(n, "wal")); !s.is_ok())
			return s;
	for (uint64_t n : tables)
		if (live.count(n) == 0)
			if (Status s = env_.remove(path(n, "sst")); !s.is_ok())
				return s;
	if (!opt_.background)
		run_pending(l);
	return error_;
}

Status DB::new_log(uint64_t number, std::unique_ptr<WritableFile>* f) {
	Status s = env_.create(path(number, "wal"), f);
	return s.is_ok() ? env_.sync_dir(dir_) : s;
}

Status DB::open_table(uint64_t number, uint64_t size, std::string lo, std::string hi, FileRef* out) {
	auto f		= std::make_shared<TableFile>();
	f->number	= number;
	f->size		= size;
	f->smallest = std::move(lo);
	f->largest	= std::move(hi);
	f->env		= &env_;
	f->path		= path(number, "sst");
	Status s	= Table::open(env_, f->path, number, size, &cache_, &f->table);
	*out		= std::move(f);
	return s;
}

Status DB::build_table(const MemTable& mem, uint64_t number, FileRef* out) {
	std::unique_ptr<WritableFile> f;
	if (Status s = env_.create(path(number, "sst"), &f); !s.is_ok())
		return s;
	TableBuilder b(*f, opt_.block_bytes, opt_.bloom_bits);
	auto		 it = mem.iterator();
	for (it->seek_to_first(); it->valid(); it->next())
		if (Status s = b.add(it->key(), it->seq(), it->type(), it->value()); !s.is_ok())
			return s;
	if (Status s = b.finish(); !s.is_ok())
		return s;
	return open_table(number, b.size(), b.smallest(), b.largest(), out);
}

// ---- Writes ----

Status DB::write(const WriteBatch& batch, WriteOptions o) {
	if (batch.ops().empty())
		return Status::invalid_argument("empty batch");
	uint64_t size = 12;
	for (const auto& op : batch.ops())
		size += 9 + op.key.size() + op.value.size();
	if (size > (uint64_t{1} << 30))
		return Status::invalid_argument("batch larger than 1 GiB");
	Writer w{&batch, o.sync, false, {}, {}};
	return submit(w);
}

Status DB::flush() {
	Writer w{nullptr, false, false, {}, {}};
	if (Status s = submit(w); !s.is_ok())
		return s;
	Lock l(mu_);
	done_cv_.wait(l, [&] { return !imm_ || !error_.is_ok(); });
	return error_;
}

// Group commit: writers queue up, and the one at the front commits a whole group with one
// append and at most one fsync. While it is waiting for the disk, the next group forms.
Status DB::submit(Writer& w) {
	Lock l(mu_);
	writers_.push_back(&w);
	w.cv.wait(l, [&] { return w.done || writers_.front() == &w; });
	if (w.done)
		return w.status;

	Status				 s = make_room(l, w.batch == nullptr);
	std::vector<Writer*> group{&w};
	if (s.is_ok() && w.batch != nullptr) {
		std::string log;
		uint64_t	seq	 = last_seq_;
		bool		sync = false;
		group.clear();
		for (Writer* x : writers_) {
			if (x->batch == nullptr || log.size() > (1 << 20))
				break;
			log += wal_encode(x->batch->encode(seq + 1));
			seq += x->batch->ops().size();
			sync = sync || x->sync;
			group.push_back(x);
		}

		// Only the leader touches wal_ and writes to mem_, so the mutex is not needed here.
		// Log first, memtable second: readers never see a write that the log lacks.
		l.unlock();
		s = wal_->append(log);
		if (s.is_ok() && sync)
			s = wal_->sync();
		if (s.is_ok()) {
			uint64_t n = last_seq_;
			for (Writer* x : group)
				for (const auto& op : x->batch->ops())
					mem_->add(++n, op.type, op.key, op.value);
		}
		l.lock();
		// After a failed append or fsync we no longer know what the log contains, and retrying
		// fsync is unsafe: Linux may mark the lost pages clean and report success. Refuse all
		// further writes until the database is reopened.
		if (s.is_ok())
			last_seq_ = seq; // makes the whole group visible at once
		else
			error_ = s;
	}
	for (Writer* x : group) {
		writers_.pop_front();
		x->status = s;
		x->done	  = true;
		if (x != &w)
			x->cv.notify_one();
	}
	if (!writers_.empty())
		writers_.front()->cv.notify_one();
	return s;
}

// Makes sure mem_ can take more data. Called by the leader with mu_ held.
Status DB::make_room(Lock& l, bool force) {
	while (true) {
		if (!error_.is_ok())
			return error_;
		if (force ? mem_->empty() : mem_->bytes() < opt_.memtable_bytes)
			return Status::ok();
		if (imm_ || current_->levels[0].size() >= opt_.l0_stop) { // writers are too fast
			if (opt_.background)
				done_cv_.wait(l);
			else
				run_pending(l);
			continue;
		}
		const uint64_t				  number = next_file_++;
		std::unique_ptr<WritableFile> log;
		l.unlock();
		// Sync the old log before anything goes to the new one. Otherwise a crash could keep
		// new writes but lose older ones, which would not be a prefix of the history.
		Status s = wal_->sync();
		if (s.is_ok())
			s = new_log(number, &log);
		l.lock();
		if (!s.is_ok())
			return error_ = s;
		imm_		= mem_;
		has_imm_	= true;
		imm_seq_	= last_seq_;
		mem_		= std::make_shared<MemTable>();
		wal_		= std::move(log);
		wal_number_ = number;
		force		= false;
		if (opt_.background)
			work_cv_.notify_one();
		else
			run_pending(l);
	}
}

// ---- Reads ----

DB::ReadView DB::read_view(const Snapshot* snap) const {
	Lock l(mu_);
	return {mem_, imm_, current_, snap != nullptr ? snap->sequence() : last_seq_};
}

Status DB::get(std::string_view key, std::string* value, const Snapshot* snap) {
	ReadView v = read_view(snap);
	Lookup	 r = v.mem->get(key, v.seq, value);
	if (r == Lookup::kAbsent && v.imm)
		r = v.imm->get(key, v.seq, value);
	if (r == Lookup::kAbsent)
		if (Status s = v.version->get(key, v.seq, &r, value); !s.is_ok())
			return s;
	return r == Lookup::kFound ? Status::ok() : Status::not_found();
}

Status DB::scan(std::string_view lo, std::string_view hi, const ScanFn& fn, const Snapshot* snap) {
	ReadView							   v = read_view(snap);
	std::vector<std::unique_ptr<Iterator>> children;
	children.push_back(v.mem->iterator());
	if (v.imm)
		children.push_back(v.imm->iterator());
	v.version->add_iterators(&children);
	auto it = merging_iterator(std::move(children));

	std::optional<std::string> done; // key whose newest visible version was handled
	for (it->seek(lo, std::numeric_limits<uint64_t>::max()); it->valid() && it->key() < hi; it->next()) {
		if (it->seq() > v.seq || (done && *done == it->key()))
			continue;
		done = it->key();
		if (it->type() == ValueType::kPut && !fn(it->key(), it->value()))
			return Status::ok();
	}
	return it->status();
}

std::shared_ptr<const Snapshot> DB::snapshot() {
	Lock l(mu_);
	auto pos = snapshots_.insert(last_seq_);
	return {new Snapshot(last_seq_), [this, pos](const Snapshot* s) {
				Lock l2(mu_);
				snapshots_.erase(pos);
				delete s;
			}};
}

uint64_t DB::last_sequence() const {
	Lock l(mu_);
	return last_seq_;
}

std::vector<size_t> DB::files_per_level() const {
	Lock				l(mu_);
	std::vector<size_t> n;
	for (const auto& level : current_->levels)
		n.push_back(level.size());
	return n;
}

// ---- Flush and compaction ----

void DB::background_loop() {
	Lock l(mu_);
	while (true) {
		work_cv_.wait(l, [&] { return stop_ || (error_.is_ok() && (imm_ || pick_compaction())); });
		if (stop_)
			return;
		busy_ = true;
		run_pending(l);
		busy_ = false;
		done_cv_.notify_all();
	}
}

void DB::run_pending(Lock& l) {
	while (error_.is_ok() && !stop_) {
		Status s;
		if (imm_)
			s = flush_imm(l);
		else if (auto c = pick_compaction())
			s = compact(l, std::move(*c));
		else
			return;
		if (!s.is_ok() && error_.is_ok())
			error_ = s; // reads keep working on the current version
		done_cv_.notify_all();
	}
}

Status DB::wait_idle() {
	Lock l(mu_);
	done_cv_.wait(l, [&] { return !error_.is_ok() || (!busy_ && !imm_ && !pick_compaction()); });
	return error_;
}

Status DB::flush_imm(Lock& l) {
	const uint64_t number = next_file_++, log = wal_number_, seq = imm_seq_;
	auto		   imm = imm_;
	FileRef		   f;
	l.unlock();
	Status s = build_table(*imm, number, &f);
	l.lock();
	if (!s.is_ok())
		return s;
	auto v = std::make_shared<Version>(*current_);
	v->levels[0].insert(v->levels[0].begin(), std::move(f));
	const uint64_t old_log = log_number_;
	if (s = install(l, std::move(v), log, seq); !s.is_ok())
		return s;
	imm_.reset(); // readers switch from imm_ to the new table in the same critical section
	has_imm_ = false;
	(void)env_.remove(path(old_log, "wal")); // a leftover is cleaned up at the next open
	return Status::ok();
}

// Makes v the current version, durably. The mutex is released during I/O, which is safe
// because only one thread at a time installs versions.
Status DB::install(Lock& l, std::shared_ptr<Version> v, uint64_t log_number, uint64_t flushed_seq) {
	Manifest m;
	m.next_file	  = next_file_;
	m.log_number  = log_number;
	m.flushed_seq = flushed_seq;
	for (uint32_t i = 0; i < Version::kLevels; ++i)
		for (const auto& f : v->levels[i])
			m.files.push_back({i, f->number, f->size, f->smallest, f->largest});
	l.unlock();
	Status s = atomic_write(env_, dir_, "MANIFEST", m.encode());
	l.lock();
	if (!s.is_ok()) // either manifest may be on disk now, so no file of either may be deleted
		return error_ = s;
	current_	 = std::move(v);
	log_number_	 = log_number;
	flushed_seq_ = flushed_seq;
	return s;
}

std::optional<DB::Compaction> DB::pick_compaction() const {
	const Version& v	 = *current_;
	double		   best	 = static_cast<double>(v.levels[0].size()) / static_cast<double>(opt_.l0_compact);
	int			   level = 0;
	auto		   limit = static_cast<double>(opt_.level1_bytes);
	for (int i = 1; i < Version::kLevels - 1; ++i, limit *= 10) {
		double score = static_cast<double>(v.level_bytes(i)) / limit;
		if (score > best)
			best = score, level = i;
	}
	if (best < 1)
		return std::nullopt;

	Compaction	c{level, {}};
	const auto& files = v.levels[static_cast<size_t>(level)];
	if (level == 0) {
		c.inputs[0] = files; // they overlap, so take them all
	} else { // continue behind the previous compaction of this level, to spread the work
		auto it = std::find_if(files.begin(), files.end(), [&](const FileRef& f) {
			return f->smallest > compact_after_[static_cast<size_t>(level)];
		});
		c.inputs[0] = {it == files.end() ? files.front() : *it};
	}
	std::string lo = c.inputs[0][0]->smallest, hi = c.inputs[0][0]->largest;
	for (const auto& f : c.inputs[0]) {
		lo = std::min(lo, f->smallest);
		hi = std::max(hi, f->largest);
	}
	c.inputs[1] = v.overlapping(level + 1, lo, hi);
	return c;
}

Status DB::compact(Lock& l, Compaction c) {
	const auto level = static_cast<size_t>(c.level), target = level + 1;
	if (level > 0)
		compact_after_[level] = c.inputs[0][0]->largest;

	std::vector<FileRef> outputs;
	const bool			 move_only = level > 0 && c.inputs[1].empty();
	if (move_only) {
		outputs = c.inputs[0]; // nothing to merge with: only the manifest changes
	} else {
		// Reads can only ask for sequence numbers >= oldest, now and in the future.
		const uint64_t oldest = snapshots_.empty() ? last_seq_ : *snapshots_.begin();
		const auto	   base	  = current_;

		// Can an older version of key exist below the target level?
		auto deeper = [&](std::string_view key) {
			for (size_t i = target + 1; i < Version::kLevels; ++i)
				if (!base->overlapping(static_cast<int>(i), key, key).empty())
					return true;
			return false;
		};

		std::vector<std::unique_ptr<Iterator>> children;
		if (level == 0)
			for (const auto& f : c.inputs[0])
				children.push_back(f->table->iterator(false));
		else
			children.push_back(level_iterator(c.inputs[0], false));
		children.push_back(level_iterator(c.inputs[1], false));
		auto it = merging_iterator(std::move(children));

		std::unique_ptr<WritableFile> file;
		std::unique_ptr<TableBuilder> builder;
		uint64_t					  number = 0;
		auto						  finish = [&]() -> Status {
			 if (!builder)
				 return Status::ok();
			 Status s = builder->finish();
			 FileRef f;
			 if (s.is_ok())
				 s = open_table(number, builder->size(), builder->smallest(), builder->largest(), &f);
			 outputs.push_back(std::move(f));
			 builder.reset();
			 return s;
		};

		l.unlock();
		Status					   s;
		std::optional<std::string> key;
		uint64_t				   newer = 0; // sequence number of the next newer version of key
		uint64_t				   steps = 0;
		for (it->seek_to_first(); s.is_ok() && it->valid(); it->next()) {
			if (++steps % 256 == 0 && opt_.background && has_imm_) { // do not make writers wait
				l.lock();
				s = flush_imm(l);
				done_cv_.notify_all();
				l.unlock();
				if (!s.is_ok())
					break;
			}
			const bool new_key = !key || *key != it->key();
			if (new_key) {
				key	  = it->key();
				newer = std::numeric_limits<uint64_t>::max();
			}
			// Drop a version if a newer one hides it from every reader, or if it is a
			// tombstone visible to everyone with nothing left below to hide.
			const bool drop = newer <= oldest || (it->type() == ValueType::kDelete && it->seq() <= oldest &&
												  !deeper(it->key()));
			newer = it->seq();
			if (drop)
				continue;
			// Never split the versions of one key across files: lookups check only one file.
			if (new_key && builder && builder->size() >= opt_.file_bytes)
				s = finish();
			if (s.is_ok() && !builder) {
				l.lock();
				number = next_file_++;
				l.unlock();
				s = env_.create(path(number, "sst"), &file);
				if (s.is_ok())
					builder = std::make_unique<TableBuilder>(*file, opt_.block_bytes, opt_.bloom_bits);
			}
			if (s.is_ok())
				s = builder->add(it->key(), it->seq(), it->type(), it->value());
		}
		if (s.is_ok())
			s = it->status();
		if (s.is_ok())
			s = finish();
		l.lock();
		if (!s.is_ok())
			return s;
	}

	// Edit the version that is current now: flushes may have added level 0 files meanwhile.
	auto			   v = std::make_shared<Version>(*current_);
	std::set<uint64_t> gone;
	for (const auto& in : c.inputs)
		for (const auto& f : in)
			gone.insert(f->number);
	for (size_t i : {level, target}) {
		auto& files = v->levels[i];
		files.erase(std::remove_if(files.begin(), files.end(),
								   [&](const FileRef& f) { return gone.count(f->number) != 0; }),
					files.end());
	}
	auto& files = v->levels[target];
	files.insert(files.end(), outputs.begin(), outputs.end());
	std::sort(files.begin(), files.end(),
			  [](const FileRef& a, const FileRef& b) { return a->smallest < b->smallest; });
	if (Status s = install(l, std::move(v), log_number_, flushed_seq_); !s.is_ok())
		return s;
	if (!move_only)
		for (const auto& in : c.inputs)
			for (const auto& f : in)
				f->obsolete = true;
	return Status::ok();
}

} // namespace lsmkv
