#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "db/internal_key.h"
#include "db/version_set.h"
#include "kestreldb/options.h"
#include "kestreldb/status.h"

namespace kestreldb {

struct CompactionResult {
  std::vector<FileMetadata> outputs;
  uint64_t bytes_written = 0;
  uint64_t entries_written = 0;
  uint64_t entries_dropped = 0;
};

// Executes a leveled compaction merge from task.inputs[0..1] into new sorted,
// non-overlapping SSTables at `task.level + 1`.
// Runs completely lock-free with respect to DB readers & writers; only calls
// `alloc_file_number()` when creating a fresh output SSTable.
Status ExecuteCompaction(const Options& options, const std::string& db_path,
                         const CompactionTask& task,
                         SequenceNumber smallest_snapshot,
                         const std::function<uint64_t()>& alloc_file_number,
                         CompactionResult* result);

}  // namespace kestreldb
