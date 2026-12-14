#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "kestreldb/slice.h"

namespace kestreldb {

// Builds prefix-compressed SSTable Data and Index blocks with periodic restart points
// to enable binary search inside each block.
class BlockBuilder {
 public:
  explicit BlockBuilder(int restart_interval = 16);

  void Reset();

  // Append a key-value entry. Keys MUST be added in sorted order.
  void Add(const Slice& key, const Slice& value);

  // Finalize the block by appending the restart offset array and restart count.
  Slice Finish();

  size_t CurrentSizeEstimate() const noexcept;
  bool empty() const noexcept { return buffer_.empty(); }

 private:
  int restart_interval_;
  std::string buffer_;
  std::vector<uint32_t> restarts_;
  int counter_ = 0;
  bool finished_ = false;
  std::string last_key_;
};

}  // namespace kestreldb
