#pragma once

#include <cstdint>
#include <string>
#include <utility>

namespace kestreldb {

enum class StatusCode : uint8_t {
  kOk = 0,
  kNotFound = 1,
  kCorruption = 2,
  kNotSupported = 3,
  kInvalidArgument = 4,
  kIOError = 5,
};

class Status {
 public:
  Status() noexcept : code_(StatusCode::kOk) {}

  static Status OK() noexcept { return Status(); }
  static Status NotFound(std::string msg = {}) {
    return Status(StatusCode::kNotFound, std::move(msg));
  }
  static Status Corruption(std::string msg = {}) {
    return Status(StatusCode::kCorruption, std::move(msg));
  }
  static Status NotSupported(std::string msg = {}) {
    return Status(StatusCode::kNotSupported, std::move(msg));
  }
  static Status InvalidArgument(std::string msg = {}) {
    return Status(StatusCode::kInvalidArgument, std::move(msg));
  }
  static Status IOError(std::string msg = {}) {
    return Status(StatusCode::kIOError, std::move(msg));
  }

  bool ok() const noexcept { return code_ == StatusCode::kOk; }
  bool IsNotFound() const noexcept { return code_ == StatusCode::kNotFound; }
  bool IsCorruption() const noexcept { return code_ == StatusCode::kCorruption; }
  bool IsNotSupported() const noexcept { return code_ == StatusCode::kNotSupported; }
  bool IsInvalidArgument() const noexcept { return code_ == StatusCode::kInvalidArgument; }
  bool IsIOError() const noexcept { return code_ == StatusCode::kIOError; }

  StatusCode code() const noexcept { return code_; }
  const std::string& message() const noexcept { return message_; }

  std::string ToString() const {
    const char* type = "OK";
    switch (code_) {
      case StatusCode::kOk: return "OK";
      case StatusCode::kNotFound: type = "NotFound"; break;
      case StatusCode::kCorruption: type = "Corruption"; break;
      case StatusCode::kNotSupported: type = "NotSupported"; break;
      case StatusCode::kInvalidArgument: type = "InvalidArgument"; break;
      case StatusCode::kIOError: type = "IOError"; break;
    }
    if (message_.empty()) return type;
    return std::string(type) + ": " + message_;
  }

 private:
  Status(StatusCode code, std::string msg)
      : code_(code), message_(std::move(msg)) {}

  StatusCode code_;
  std::string message_;
};

}  // namespace kestreldb
