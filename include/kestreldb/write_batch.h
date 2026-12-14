#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "kestreldb/slice.h"

namespace kestreldb {

// Atomic batch of Put/Delete mutations applied together under a single WAL record.
class WriteBatch {
 public:
  enum class OpType : uint8_t {
    kDelete = 0,
    kPut = 1,
  };

  struct Operation {
    OpType type;
    std::string key;
    std::string value;
  };

  WriteBatch() = default;

  void Put(const Slice& key, const Slice& value) {
    ops_.push_back(Operation{OpType::kPut, key.ToString(), value.ToString()});
    approx_bytes_ += 1 + key.size() + value.size() + 8;
  }

  void Delete(const Slice& key) {
    ops_.push_back(Operation{OpType::kDelete, key.ToString(), {}});
    approx_bytes_ += 1 + key.size() + 4;
  }

  void Clear() {
    ops_.clear();
    approx_bytes_ = 0;
  }

  size_t Count() const noexcept { return ops_.size(); }
  bool Empty() const noexcept { return ops_.empty(); }
  size_t ApproximateSize() const noexcept { return approx_bytes_; }
  const std::vector<Operation>& Operations() const noexcept { return ops_; }

 private:
  std::vector<Operation> ops_;
  size_t approx_bytes_ = 0;
};

}  // namespace kestreldb
