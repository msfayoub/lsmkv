#include "lsmkv/fault_env.hpp"

#include <set>

namespace lsmkv {
namespace {
void write_at(std::string* s, uint64_t off, std::string_view d) {
	if (s->size() < off + d.size())
		s->resize(off + d.size(), '\0');
	s->replace(off, d.size(), d);
}
} // namespace

class FaultFile : public WritableFile, public RandomFile {
  public:
	FaultFile(FaultEnv& e, std::shared_ptr<FaultEnv::Inode> n) : env_(e), node_(std::move(n)) {}

	Status append(std::string_view d) override { return do_write(UINT64_MAX, d); }
	Status write(uint64_t off, std::string_view d) override { return do_write(off, d); }
	Status read(uint64_t off, size_t n, std::string* out) const override {
		std::lock_guard<std::mutex> l(env_.mu_);
		*out = off < node_->live.size() ? node_->live.substr(off, n) : "";
		return Status::ok();
	}
	Status sync() override {
		std::lock_guard<std::mutex> l(env_.mu_);
		if (Status s = env_.charge(); !s.is_ok())
			return s;
		for (auto& [off, d] : node_->pending)
			write_at(&node_->durable, off, d);
		node_->pending.clear();
		return Status::ok();
	}

  private:
	Status do_write(uint64_t off, std::string_view d) {
		std::lock_guard<std::mutex> l(env_.mu_);
		Status						s = env_.charge();
		if (!s.is_ok())
			d = d.substr(0, d.size() / 2); // a failed write may be partial
		if (off == UINT64_MAX)
			off = node_->live.size();
		write_at(&node_->live, off, d);
		node_->pending.emplace_back(off, d);
		return s;
	}
	FaultEnv&						 env_;
	std::shared_ptr<FaultEnv::Inode> node_;
};

Status FaultEnv::charge() {
	if (power_ == 0)
		return Status::io_error("simulated power loss");
	if (power_ > 0)
		--power_;
	if (once_ >= 0 && once_-- == 0)
		return Status::io_error("injected I/O error");
	return Status::ok();
}
void FaultEnv::power_off_after(int64_t n) {
	std::lock_guard<std::mutex> l(mu_);
	power_ = n;
}
void FaultEnv::fail_once(int64_t n) {
	std::lock_guard<std::mutex> l(mu_);
	once_ = n;
}

Status FaultEnv::list_dir(const std::string& path, std::vector<std::string>* names) {
	std::lock_guard<std::mutex> l(mu_);
	names->clear();
	for (auto& [name, _] : live_)
		if (name.rfind(path + "/", 0) == 0)
			names->push_back(name.substr(path.size() + 1));
	return Status::ok();
}
bool FaultEnv::file_exists(const std::string& path) {
	std::lock_guard<std::mutex> l(mu_);
	return live_.count(path) != 0;
}
Status FaultEnv::read_file(const std::string& path, std::string* out) {
	std::lock_guard<std::mutex> l(mu_);
	auto						it = live_.find(path);
	if (it == live_.end())
		return Status::io_error("no such file: " + path);
	*out = it->second->live;
	return Status::ok();
}
Status FaultEnv::create(const std::string& path, std::unique_ptr<WritableFile>* f) {
	std::lock_guard<std::mutex> l(mu_);
	if (Status s = charge(); !s.is_ok())
		return s;
	auto n = live_[path] = std::make_shared<Inode>();
	*f					 = std::make_unique<FaultFile>(*this, n);
	return Status::ok();
}
Status FaultEnv::open_append(const std::string& path, std::unique_ptr<WritableFile>* f) {
	std::lock_guard<std::mutex> l(mu_);
	auto&						n = live_[path];
	if (!n)
		n = std::make_shared<Inode>();
	*f = std::make_unique<FaultFile>(*this, n);
	return Status::ok();
}
Status FaultEnv::open_random(const std::string& path, std::unique_ptr<RandomFile>* f) {
	std::lock_guard<std::mutex> l(mu_);
	auto&						n = live_[path];
	if (!n)
		n = std::make_shared<Inode>();
	*f = std::make_unique<FaultFile>(*this, n);
	return Status::ok();
}
Status FaultEnv::truncate(const std::string& path, uint64_t size) {
	std::lock_guard<std::mutex> l(mu_);
	if (Status s = charge(); !s.is_ok())
		return s;
	Inode& n = *live_.at(path);
	n.live.resize(size);
	n.durable = n.live;
	n.pending.clear();
	return Status::ok();
}
Status FaultEnv::rename(const std::string& from, const std::string& to) {
	std::lock_guard<std::mutex> l(mu_);
	if (Status s = charge(); !s.is_ok())
		return s;
	live_[to] = live_.at(from);
	live_.erase(from);
	return Status::ok();
}
Status FaultEnv::remove(const std::string& path) {
	std::lock_guard<std::mutex> l(mu_);
	if (Status s = charge(); !s.is_ok())
		return s;
	return live_.erase(path) != 0 ? Status::ok() : Status::io_error("no such file: " + path);
}
Status FaultEnv::sync_dir(const std::string&) { // tests use one directory per env
	std::lock_guard<std::mutex> l(mu_);
	if (Status s = charge(); !s.is_ok())
		return s;
	durable_ = live_;
	return Status::ok();
}

void FaultEnv::crash(std::mt19937_64& rng) {
	std::lock_guard<std::mutex> l(mu_);
	power_ = once_ = -1;

	std::set<std::string> names;
	for (auto& [n, _] : live_)
		names.insert(n);
	for (auto& [n, _] : durable_)
		names.insert(n);
	std::map<std::string, std::shared_ptr<Inode>> after;
	std::set<Inode*>							  inodes;
	for (auto& n : names) {
		auto& dir = rng() % 2 == 0 ? live_ : durable_;
		if (auto it = dir.find(n); it != dir.end()) {
			after[n] = it->second;
			inodes.insert(it->second.get());
		}
	}

	const auto mode = rng() % 3; // 0: nothing unsynced survives, 1: all of it, 2: a mix
	for (auto& [name, node] : after) {
		if (inodes.erase(node.get()) == 0)
			continue; // already handled under another name
		for (auto& [off, d] : node->pending) {
			const auto fate = mode == 0 ? 0 : mode == 1 ? 1 : rng() % 6;
			if (fate == 0)
				continue;
			if (fate <= 3) {
				write_at(&node->durable, off, d);
			} else {
				for (size_t i = 0; i < d.size();) {
					size_t n = std::min(d.size() - i, 512 - (off + i) % 512);
					if (rng() % 2 == 0) {
						std::string sector = d.substr(i, n);
						if (fate == 5 && rng() % 4 == 0)
							for (char& c : sector)
								c = static_cast<char>(rng());
						write_at(&node->durable, off + i, sector);
					}
					i += n;
				}
			}
		}
		node->pending.clear();
		node->live = node->durable;
	}
	live_ = durable_ = after;
}

} // namespace lsmkv
