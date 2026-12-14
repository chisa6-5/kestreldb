#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

#include "kestreldb/iterator.h"
#include "kestreldb/options.h"
#include "kestreldb/slice.h"
#include "kestreldb/status.h"
#include "table/block.h"
#include "table/format.h"
#include "util/lru_cache.h"

namespace kestreldb {

// Immutable SSTable (.sst) reader with Bloom filter short-circuiting and
// Sharded LRU Block Cache integration. Thread-safe.
class Table : public std::enable_shared_from_this<Table> {
 public:
  static Status Open(const Options& options, uint64_t file_number,
                     const std::string& file_path,
                     std::shared_ptr<ShardedLRUCache> block_cache,
                     std::shared_ptr<Table>* table_out);

  ~Table();

  Table(const Table&) = delete;
  Table& operator=(const Table&) = delete;

  // Point lookup for an InternalKey (user_key + snapshot seq).
  // Sets *found = true if a matching user_key with seq <= target seq was located.
  // If that entry is a tombstone, *deleted = true; otherwise *value_out receives the value.
  Status InternalGet(const ReadOptions& options, const Slice& internal_key,
                     std::string* value_out, bool* found, bool* deleted,
                     std::atomic<uint64_t>* bloom_rejects = nullptr,
                     ReadProbe* probe = nullptr) const;

  // Two-level iterator over all InternalKey-Value entries in this SSTable.
  std::unique_ptr<Iterator> NewIterator(const ReadOptions& options) const;

  uint64_t FileNumber() const noexcept { return file_number_; }
  uint64_t FileSize() const noexcept { return file_size_; }

  Status ReadBlock(const ReadOptions& options, const BlockHandle& handle,
                   std::shared_ptr<const std::string>* out,
                   ReadProbe* probe = nullptr) const;

 private:
  Table(uint64_t file_number, uint64_t file_size, FILE* file,
        std::shared_ptr<ShardedLRUCache> block_cache);

  Status ReadRawBlockFromDisk(const BlockHandle& handle, bool verify_checksum,
                              std::shared_ptr<const std::string>* out) const;

  uint64_t file_number_;
  uint64_t file_size_;
  mutable std::mutex file_mu_;
  FILE* file_ = nullptr;
  std::shared_ptr<ShardedLRUCache> block_cache_;

  std::unique_ptr<Block> index_block_;
  std::string filter_data_;
};

}  // namespace kestreldb
