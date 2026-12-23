#include "lsmkv/env.hpp"

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lsmkv {
namespace {

Status errno_status(const std::string& what) {
	return Status::io_error(what + ": " + std::strerror(errno));
}

struct Fd {
	int fd;
	explicit Fd(int f) : fd(f) {}
	Fd(const Fd&)			 = delete;
	Fd& operator=(const Fd&) = delete;
	~Fd() {
		if (fd >= 0)
			::close(fd);
	}
};

class PosixFile : public WritableFile, public RandomFile {
  public:
	PosixFile(int fd, std::string path, Env& env) : fd_(fd), path_(std::move(path)), env_(env) {}

	Status append(std::string_view d) override {
		return write_all(d, [this](const char* p, size_t n, size_t) { return ::write(fd_.fd, p, n); });
	}
	Status write(uint64_t off, std::string_view d) override {
		return write_all(d, [this, off](const char* p, size_t n, size_t done) {
			return ::pwrite(fd_.fd, p, n, static_cast<off_t>(off + done));
		});
	}
	Status read(uint64_t off, size_t n, std::string* out) const override {
		out->resize(n);
		size_t done = 0;
		while (done < n) {
			ssize_t r = ::pread(fd_.fd, &(*out)[done], n - done, static_cast<off_t>(off + done));
			if (r < 0 && errno == EINTR)
				continue;
			if (r < 0)
				return errno_status("read " + path_);
			if (r == 0)
				break;
			done += static_cast<size_t>(r);
		}
		out->resize(done);
		return Status::ok();
	}
	Status sync() override {
		++env_.syncs;
		return ::fdatasync(fd_.fd) == 0 ? Status::ok() : errno_status("fsync " + path_);
	}

  private:
	template <typename F> Status write_all(std::string_view d, F io) {
		size_t done = 0;
		while (done < d.size()) { // writes may be partial or interrupted
			ssize_t n = io(d.data() + done, d.size() - done, done);
			if (n < 0 && errno == EINTR)
				continue;
			if (n < 0)
				return errno_status("write " + path_);
			done += static_cast<size_t>(n);
		}
		env_.bytes_written += d.size();
		return Status::ok();
	}

	Fd			fd_;
	std::string path_;
	Env&		env_;
};

struct PosixLock : FileLock {
	explicit PosixLock(int f) : fd(f) {}
	Fd fd; // closing it releases the lock
};

class PosixEnv : public Env {
  public:
	Status create_dir(const std::string& path) override {
		if (::mkdir(path.c_str(), 0755) == 0) {
			auto slash = path.find_last_of('/');
			return sync_dir(slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash));
		}
		struct stat st {};
		if (errno == EEXIST && ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
			return Status::ok();
		return errno_status("mkdir " + path);
	}
	Status list_dir(const std::string& path, std::vector<std::string>* names) override {
		names->clear();
		DIR* d = ::opendir(path.c_str());
		if (d == nullptr)
			return errno_status("opendir " + path);
		while (dirent* e = ::readdir(d))
			names->emplace_back(e->d_name);
		::closedir(d);
		return Status::ok();
	}
	bool file_exists(const std::string& path) override { return ::access(path.c_str(), F_OK) == 0; }

	Status read_file(const std::string& path, std::string* out) override {
		out->clear();
		Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
		if (fd.fd < 0)
			return errno_status("open " + path);
		char buf[1 << 16];
		while (true) {
			ssize_t n = ::read(fd.fd, buf, sizeof buf);
			if (n > 0)
				out->append(buf, static_cast<size_t>(n));
			else if (n == 0)
				return Status::ok();
			else if (errno != EINTR)
				return errno_status("read " + path);
		}
	}
	Status create(const std::string& p, std::unique_ptr<WritableFile>* f) override {
		return open_file(p, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, f);
	}
	Status open_append(const std::string& p, std::unique_ptr<WritableFile>* f) override {
		return open_file(p, O_WRONLY | O_CREAT | O_APPEND, f);
	}
	Status open_random(const std::string& p, std::unique_ptr<RandomFile>* f) override {
		return open_file(p, O_RDWR | O_CREAT, f);
	}
	Status truncate(const std::string& path, uint64_t size) override {
		Fd fd(::open(path.c_str(), O_WRONLY | O_CLOEXEC));
		if (fd.fd < 0 || ::ftruncate(fd.fd, static_cast<off_t>(size)) != 0 || ::fsync(fd.fd) != 0)
			return errno_status("truncate " + path);
		return Status::ok();
	}
	Status rename(const std::string& a, const std::string& b) override {
		return ::rename(a.c_str(), b.c_str()) == 0 ? Status::ok() : errno_status("rename " + a);
	}
	Status remove(const std::string& p) override {
		return ::unlink(p.c_str()) == 0 ? Status::ok() : errno_status("unlink " + p);
	}
	Status sync_dir(const std::string& path) override {
		Fd fd(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
		return fd.fd >= 0 && ::fsync(fd.fd) == 0 ? Status::ok() : errno_status("fsync dir " + path);
	}
	Status lock(const std::string& path, std::unique_ptr<FileLock>* l) override {
		auto lk = std::make_unique<PosixLock>(::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644));
		if (lk->fd.fd < 0)
			return errno_status("open " + path);
		if (::flock(lk->fd.fd, LOCK_EX | LOCK_NB) != 0)
			return Status::busy("database is already open: " + path);
		*l = std::move(lk);
		return Status::ok();
	}

  private:
	template <typename T>
	Status open_file(const std::string& path, int flags, std::unique_ptr<T>* f) {
		int fd = ::open(path.c_str(), flags | O_CLOEXEC, 0644);
		if (fd < 0)
			return errno_status("open " + path);
		*f = std::make_unique<PosixFile>(fd, path, *this);
		return Status::ok();
	}
};

} // namespace

Env& posix_env() {
	static PosixEnv env;
	return env;
}

Status atomic_write(Env& env, const std::string& dir, const std::string& name, std::string_view data) {
	const std::string			  path = dir + "/" + name, tmp = path + ".tmp";
	std::unique_ptr<WritableFile> f;
	Status						  s = env.create(tmp, &f);
	if (s.is_ok())
		s = f->append(data);
	if (s.is_ok())
		s = f->sync();
	// Before the new content becomes visible, everything it refers to must be durable,
	// including the directory entries of files created earlier.
	if (s.is_ok())
		s = env.sync_dir(dir);
	if (s.is_ok())
		s = env.rename(tmp, path);
	if (s.is_ok())
		s = env.sync_dir(dir);
	return s;
}

} // namespace lsmkv
