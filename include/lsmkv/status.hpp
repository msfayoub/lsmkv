#pragma once
#include <string>
#include <utility>

namespace lsmkv {

// Result of an operation. Must not be ignored: a dropped fsync error is a lost write.
class [[nodiscard]] Status {
  public:
	enum class Code { kOk, kNotFound, kCorruption, kIOError, kInvalidArgument, kBusy };

	Status() = default;
	static Status ok() { return {}; }
	static Status not_found() { return {Code::kNotFound, "not found"}; }
	static Status corruption(std::string m) { return {Code::kCorruption, std::move(m)}; }
	static Status io_error(std::string m) { return {Code::kIOError, std::move(m)}; }
	static Status invalid_argument(std::string m) { return {Code::kInvalidArgument, std::move(m)}; }

	static Status busy(std::string m) { return {Code::kBusy, std::move(m)}; }

	bool			   is_ok() const { return code_ == Code::kOk; }
	bool			   is_not_found() const { return code_ == Code::kNotFound; }
	bool			   is_busy() const { return code_ == Code::kBusy; }
	Code			   code() const { return code_; }
	const std::string& message() const { return message_; }

  private:
	Status(Code c, std::string m) : code_(c), message_(std::move(m)) {}
	Code		code_ = Code::kOk;
	std::string message_;
};

} // namespace lsmkv
