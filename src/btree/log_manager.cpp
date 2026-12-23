#include "lsmkv/btree/log_manager.hpp"

#include "lsmkv/coding.hpp"
#include "lsmkv/crc32c.hpp"
#include "lsmkv/wal.hpp"

#include <cstdio>

namespace lsmkv::btree {
namespace {
std::string_view strip_lsn(std::string_view payload, Lsn expected) {
	Lsn lsn = 0;
	if (!get_fixed(&payload, &lsn) || lsn != expected)
		throw Failure{Status::corruption("log record has the wrong LSN")};
	return payload;
}
} // namespace

std::string LogManager::path(Lsn start) const {
	char buf[40];
	std::snprintf(buf, sizeof buf, "/%020llu.log", static_cast<unsigned long long>(start));
	return dir_ + buf;
}

void LogManager::start_segment(Lsn start) {
	check(env_.create(path(start), &out_));
	check(env_.sync_dir(dir_));
	check(env_.open_random(path(start), &segments_[start]));
}

void LogManager::open(Lsn from, const RecordFn& fn) {
	std::vector<std::string> names;
	check(env_.list_dir(dir_, &names));
	std::map<Lsn, std::string> found;
	for (const auto& n : names)
		if (n.size() == 24 && n.substr(20) == ".log")
			found[std::stoull(n)] = dir_ + "/" + n;
	if (found.empty()) {
		if (from > 1)
			throw Failure{Status::corruption("log is missing")};
		start_segment(1);
		return;
	}

	bool first = true, intact = true;
	Lsn	 last = 0;
	for (auto& [start, file] : found) {
		if (auto next = found.upper_bound(start); next != found.end() && next->first <= from)
			continue; // ends before the part we need; still kept until drop_before()
		if (first && start > from)
			throw Failure{Status::corruption("log starts too late")};
		if (!intact || (!first && start != end_)) { // cannot follow an invalid tail
			check(env_.remove(file));
			intact = false;
			continue;
		}
		std::string data;
		check(env_.read_file(file, &data));
		Lsn	   pos	 = start;
		size_t valid = wal_replay(data, [&](std::string_view p) {
			  Lsn lsn = 0;
			  if (!get_fixed(&p, &lsn) || lsn != pos)
				  return false;
			  if (pos >= from)
				  fn(pos, p);
			  pos += kWalHeaderSize + 8 + p.size();
			  return true;
		  });
		if (valid < data.size()) {
			dropped_ += data.size() - valid;
			intact = false;
			// Appending behind a bad record would hide the new records from the next recovery.
			check(env_.truncate(file, valid));
		}
		end_  = start + valid;
		first = false;
		last  = start;
		check(env_.open_random(file, &segments_[start]));
	}
	for (auto& [start, file] : found)
		if (start < last && segments_.count(start) == 0)
			check(env_.open_random(file, &segments_[start]));
	check(env_.open_append(path(last), &out_));
	// After a plain process restart the tail may exist only in the page cache.
	check(out_->sync());
	check(env_.sync_dir(dir_));
	durable_ = end_;
}

void LogManager::scan(Lsn from, const RecordFn& fn) {
	for (auto it = segments_.begin(); it != segments_.end(); ++it) {
		auto next = std::next(it);
		if (next != segments_.end() && next->first <= from)
			continue;
		std::string data;
		check(env_.read_file(path(it->first), &data));
		Lsn pos = it->first;
		wal_replay(data, [&](std::string_view p) {
			if (pos >= from)
				fn(pos, strip_lsn(p, pos));
			pos += kWalHeaderSize + p.size();
			return true;
		});
	}
}

Lsn LogManager::append(std::string_view payload) {
	if (end_ - segments_.rbegin()->first >= segment_bytes_) {
		flush_all(); // the old segment must be durable before the new one gets data
		start_segment(end_);
	}
	const Lsn	lsn = end_;
	std::string p;
	p.reserve(8 + payload.size());
	put_fixed(&p, lsn);
	p.append(payload);
	buffer_ += wal_encode(p);
	end_ += kWalHeaderSize + p.size();
	if (buffer_.size() > (1 << 20))
		write_out();
	return lsn;
}

void LogManager::write_out() {
	if (buffer_.empty())
		return;
	check(out_->append(buffer_));
	buffer_.clear();
}

void LogManager::flush(Lsn upto) {
	if (upto < durable_)
		return;
	write_out();
	check(out_->sync());
	durable_ = end_;
}

std::string LogManager::read(Lsn lsn) {
	write_out();
	auto it = segments_.upper_bound(lsn);
	if (it == segments_.begin())
		throw Failure{Status::corruption("log record was already dropped")};
	--it;
	std::string head, rec;
	check(it->second->read(lsn - it->first, kWalHeaderSize, &head));
	std::string_view h(head);
	uint32_t		 crc = 0, len = 0;
	if (!get_fixed(&h, &crc) || !get_fixed(&h, &len))
		throw Failure{Status::corruption("log record out of range")};
	check(it->second->read(lsn - it->first + 4, size_t{len} + 4, &rec));
	if (rec.size() != size_t{len} + 4 || crc32c(rec) != crc)
		throw Failure{Status::corruption("bad log record")};
	return std::string(strip_lsn(std::string_view(rec).substr(4), lsn));
}

void LogManager::drop_before(Lsn lsn) {
	while (segments_.size() > 1 && std::next(segments_.begin())->first <= lsn) {
		const Lsn start = segments_.begin()->first;
		segments_.erase(segments_.begin());
		check(env_.remove(path(start)));
	}
}

} // namespace lsmkv::btree
