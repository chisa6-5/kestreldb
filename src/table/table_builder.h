#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "kestreldb/options.h"
#include "kestreldb/slice.h"
#include "kestreldb/status.h"
#include "table/block_builder.h"
#include "table/format.h"

namespace kestreldb {

// Streams sorted InternalKey-Value pairs into an immutable SSTable (.sst) file.
class TableBuilder {
 public:
  TableBuilder(const Options& options, const std::string& file_path);
  ~TableBuilder();

  TableBuilder(const TableBuilder&) = delete;
  TableBuilder& operator=(const TableBuilder&) = delete;

  // Add an entry. Keys must be strictly increasing under InternalKeyComparator.
  void Add(const Slice& internal_key, const Slice& value);

  // Flush pending data block, write Bloom filter block, Index block, Footer, and fsync.
  Status Finish();

  // Abandon building and close/remove the partially written file.
  void Abandon();

  Status status() const { return status_; }
  uint64_t NumEntries() const noexcept { return num_entries_; }
  uint64_t FileSize() const noexcept { return offset_; }
  const std::string& SmallestKey() const noexcept { return smallest_key_; }
  const std::string& LargestKey() const noexcept { return largest_key_; }

 private:
  void FlushDataBlock();
  void WriteBlock(BlockBuilder* block, BlockHandle* handle, bool allow_compression);
  void WriteRawBlock(const Slice& block_contents, CompressionType type,
                     BlockHandle* handle);

  Options options_;
  std::string file_path_;
  FILE* file_ = nullptr;
  Status status_;

  uint64_t offset_ = 0;
  uint64_t num_entries_ = 0;
  bool closed_ = false;

  BlockBuilder data_block_;
  BlockBuilder index_block_;

  std::string last_key_;
  std::string smallest_key_;
  std::string largest_key_;
  bool pending_index_entry_ = false;
  BlockHandle pending_handle_;

  // Unique user keys collected for the SSTable Bloom Filter.
  std::vector<std::string> filter_user_keys_;
  std::string last_user_key_;
};

}  // namespace kestreldb
