#pragma once

#include <memory>
#include <string>

#include "kestreldb/iterator.h"
#include "kestreldb/options.h"
#include "kestreldb/slice.h"
#include "kestreldb/snapshot.h"
#include "kestreldb/status.h"
#include "kestreldb/write_batch.h"

namespace kestreldb {

// Primary embedded LSM-Tree key-value database handle.
// All public methods are thread-safe.
class DB {
 public:
  // Database paths are UTF-8 on Windows and native byte strings on POSIX.
  static Status Open(const Options& options, const std::string& path,
                     std::unique_ptr<DB>* db_out);

  DB() = default;
  virtual ~DB() = default;

  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;

  virtual Status Put(const WriteOptions& options, const Slice& key,
                     const Slice& value) = 0;

  virtual Status Delete(const WriteOptions& options, const Slice& key) = 0;

  virtual Status Write(const WriteOptions& options, const WriteBatch& batch) = 0;

  virtual Status Get(const ReadOptions& options, const Slice& key,
                     std::string* value) = 0;

  // Create an ordered iterator over the DB (caller owns returned pointer).
  virtual std::unique_ptr<Iterator> NewIterator(const ReadOptions& options) = 0;

  // Capture an MVCC point-in-time snapshot. Must be released with ReleaseSnapshot().
  virtual const Snapshot* GetSnapshot() = 0;
  virtual void ReleaseSnapshot(const Snapshot* snapshot) = 0;

  // Force memtable flush to L0 SSTable.
  virtual Status Flush() = 0;

  // Trigger full leveled compaction across all non-empty levels.
  virtual Status CompactAll() = 0;

  // Run one compaction from level to level + 1 without forcing a flush.
  // L0 selects all its files. Higher levels select the largest file.
  virtual Status CompactLevel(int level) = 0;

  // Retrieve live engine telemetry and level statistics.
  virtual DBStats GetStats() const = 0;

  // Copy the current SSTable layout without scanning data or warming the cache.
  virtual std::vector<LiveFile> GetLiveFiles() const = 0;

  // Destroy a database directory and all of its files.
  static Status DestroyDB(const std::string& path);
};

}  // namespace kestreldb
