#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "kestreldb/iterator.h"
#include "kestreldb/slice.h"

namespace kestreldb {

// Immutable decoded SSTable block supporting O(log R) binary search via restart points.
class Block {
 public:
  explicit Block(std::shared_ptr<const std::string> contents);

  size_t size() const noexcept { return size_; }
  bool valid() const noexcept { return valid_; }

  // Creates an iterator over this block.
  // If use_internal_comparator is true, keys are compared as InternalKeys;
  // otherwise raw bytewise comparison is used.
  std::unique_ptr<Iterator> NewIterator(bool use_internal_comparator = true) const;

 private:
  uint32_t NumRestarts() const noexcept;

  std::shared_ptr<const std::string> contents_;
  const char* data_ = nullptr;
  size_t size_ = 0;
  uint32_t restart_offset_ = 0;
  bool valid_ = false;
};

}  // namespace kestreldb
