#pragma once

#include <cstdint>
#include <cstring>
#include <string>

#include "kestreldb/slice.h"
#include "util/coding.h"

namespace kestreldb {

using SequenceNumber = uint64_t;
constexpr SequenceNumber kMaxSequenceNumber = (1ULL << 56) - 1;

enum ValueType : uint8_t {
  kTypeDeletion = 0x0,
  kTypeValue = 0x1,
};

constexpr ValueType kValueTypeForSeek = kTypeValue;

inline uint64_t PackSequenceAndType(SequenceNumber seq, ValueType type) noexcept {
  return (seq << 8) | static_cast<uint64_t>(type);
}

struct ParsedInternalKey {
  Slice user_key;
  SequenceNumber sequence = 0;
  ValueType type = kTypeValue;
};

inline void AppendInternalKey(std::string* result, const ParsedInternalKey& key) {
  result->append(key.user_key.data(), key.user_key.size());
  coding::PutFixed64(result, PackSequenceAndType(key.sequence, key.type));
}

inline std::string MakeInternalKey(const Slice& user_key, SequenceNumber seq,
                                   ValueType type) {
  std::string out;
  out.reserve(user_key.size() + 8);
  out.append(user_key.data(), user_key.size());
  coding::PutFixed64(&out, PackSequenceAndType(seq, type));
  return out;
}

inline bool ParseInternalKey(const Slice& internal_key, ParsedInternalKey* result) noexcept {
  if (internal_key.size() < 8) return false;
  const uint64_t tag = coding::DecodeFixed64(internal_key.data() + internal_key.size() - 8);
  const uint8_t type = static_cast<uint8_t>(tag & 0xFFU);
  if (type > kTypeValue) return false;
  result->sequence = tag >> 8;
  result->type = static_cast<ValueType>(type);
  result->user_key = Slice(internal_key.data(), internal_key.size() - 8);
  return true;
}

inline Slice ExtractUserKey(const Slice& internal_key) noexcept {
  if (internal_key.size() < 8) return Slice();
  return Slice(internal_key.data(), internal_key.size() - 8);
}

// Orders internal keys by:
//   1. user_key ascending (lexicographical)
//   2. sequence number descending (newest version first)
//   3. value type descending
struct InternalKeyComparator {
  static int Compare(const Slice& a, const Slice& b) noexcept {
    Slice ua = ExtractUserKey(a);
    Slice ub = ExtractUserKey(b);
    int r = ua.compare(ub);
    if (r != 0) return r;
    const uint64_t anum =
        (a.size() >= 8) ? coding::DecodeFixed64(a.data() + a.size() - 8) : 0;
    const uint64_t bnum =
        (b.size() >= 8) ? coding::DecodeFixed64(b.data() + b.size() - 8) : 0;
    if (anum > bnum) return -1;
    if (anum < bnum) return +1;
    return 0;
  }

  bool operator()(const Slice& a, const Slice& b) const noexcept {
    return Compare(a, b) < 0;
  }
};

// Stack-optimized lookup key avoiding heap allocation for short keys.
class LookupKey {
 public:
  LookupKey(const Slice& user_key, SequenceNumber snapshot_seq) {
    const size_t usize = user_key.size();
    const size_t needed = usize + 8;
    if (needed <= sizeof(space_)) {
      buf_ = space_;
    } else {
      heap_buf_.resize(needed);
      buf_ = heap_buf_.data();
    }
    if (usize > 0) {
      std::memcpy(buf_, user_key.data(), usize);
    }
    coding::EncodeFixed64(buf_ + usize,
                          PackSequenceAndType(snapshot_seq, kValueTypeForSeek));
    size_ = needed;
  }

  Slice internal_key() const noexcept { return Slice(buf_, size_); }
  Slice user_key() const noexcept { return Slice(buf_, size_ - 8); }

 private:
  char space_[200];
  std::string heap_buf_;
  char* buf_ = nullptr;
  size_t size_ = 0;
};

}  // namespace kestreldb
