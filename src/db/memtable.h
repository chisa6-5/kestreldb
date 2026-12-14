#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>

#include "db/internal_key.h"
#include "db/skiplist.h"
#include "kestreldb/iterator.h"
#include "kestreldb/slice.h"
#include "util/arena.h"

namespace kestreldb {

// In-memory write buffer backed by an Arena and lock-free-read SkipList.
// Shared via std::shared_ptr<MemTable> so concurrent readers never block flushes.
class MemTable : public std::enable_shared_from_this<MemTable> {
 public:
  MemTable();
  ~MemTable() = default;

  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  // Insert an entry (single-writer synchronized by DBImpl).
  void Add(SequenceNumber seq, ValueType type, const Slice& key, const Slice& value);

  // Point lookup for LookupKey (thread-safe for concurrent readers).
  // Sets *found = true if user_key matches (with seq <= lookup_key.seq).
  // If that entry is a deletion tombstone, sets *deleted = true.
  bool Get(const LookupKey& key, std::string* value, bool* deleted,
           SequenceNumber* sequence = nullptr) const;

  // Ordered iterator over InternalKey -> Value entries.
  std::unique_ptr<Iterator> NewIterator() const;

  size_t ApproximateMemoryUsage() const noexcept { return arena_.MemoryUsage(); }
  uint64_t EntryCount() const noexcept {
    return entry_count_.load(std::memory_order_relaxed);
  }

  struct KeyComparator {
    int operator()(const char* a, const char* b) const noexcept;
  };

 private:
  using Table = SkipList<const char*, KeyComparator>;

  Arena arena_;
  Table table_;
  std::atomic<uint64_t> entry_count_{0};
};

}  // namespace kestreldb
