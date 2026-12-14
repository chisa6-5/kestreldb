#pragma once

#include <cassert>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>

namespace kestreldb {

// Non-owning zero-copy view over a byte buffer.
class Slice {
 public:
  Slice() noexcept : data_(""), size_(0) {}
  Slice(const char* d, size_t n) noexcept : data_(d), size_(n) {}
  Slice(const std::string& s) noexcept : data_(s.data()), size_(s.size()) {}
  Slice(std::string_view sv) noexcept : data_(sv.data()), size_(sv.size()) {}
  Slice(const char* s) noexcept : data_(s), size_(std::strlen(s)) {}

  const char* data() const noexcept { return data_; }
  size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }

  char operator[](size_t n) const noexcept {
    assert(n < size_);
    return data_[n];
  }

  void clear() noexcept {
    data_ = "";
    size_ = 0;
  }

  void remove_prefix(size_t n) noexcept {
    assert(n <= size_);
    data_ += n;
    size_ -= n;
  }

  std::string ToString() const { return std::string(data_, size_); }
  std::string_view ToStringView() const noexcept { return std::string_view(data_, size_); }

  int compare(const Slice& b) const noexcept {
    const size_t min_len = (size_ < b.size_) ? size_ : b.size_;
    int r = (min_len > 0) ? std::memcmp(data_, b.data_, min_len) : 0;
    if (r == 0) {
      if (size_ < b.size_) r = -1;
      else if (size_ > b.size_) r = +1;
    }
    return r;
  }

  bool starts_with(const Slice& x) const noexcept {
    return (size_ >= x.size_) &&
           (x.size_ == 0 || std::memcmp(data_, x.data_, x.size_) == 0);
  }

 private:
  const char* data_;
  size_t size_;
};

inline bool operator==(const Slice& x, const Slice& y) noexcept {
  return x.size() == y.size() &&
         (x.size() == 0 || std::memcmp(x.data(), y.data(), x.size()) == 0);
}

inline bool operator!=(const Slice& x, const Slice& y) noexcept { return !(x == y); }
inline bool operator<(const Slice& x, const Slice& y) noexcept { return x.compare(y) < 0; }

}  // namespace kestreldb
