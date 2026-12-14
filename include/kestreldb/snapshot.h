#pragma once

#include <cstdint>

namespace kestreldb {

// Opaque handle representing a consistent MVCC point-in-time database state.
class Snapshot {
 public:
  virtual ~Snapshot() = default;
  virtual uint64_t sequence() const noexcept = 0;
};

}  // namespace kestreldb
