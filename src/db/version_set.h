#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "db/internal_key.h"
#include "db/wal.h"
#include "kestreldb/iterator.h"
#include "kestreldb/options.h"
#include "kestreldb/slice.h"
#include "kestreldb/status.h"
#include "table/table.h"
#include "util/lru_cache.h"

namespace kestreldb {

struct FileMetadata {
  uint64_t file_number = 0;
  uint64_t file_size = 0;
  std::string smallest;  // Smallest InternalKey in SSTable
  std::string largest;   // Largest InternalKey in SSTable
  std::shared_ptr<Table> table;
};

// Immutable snapshot of the LSM-Tree level layout.
// Readers hold a shared_ptr<const Version> without blocking flushes or compactions.
class Version {
 public:
  explicit Version(int max_levels) : levels_(static_cast<size_t>(max_levels)) {}

  int NumLevels() const noexcept { return static_cast<int>(levels_.size()); }
  const std::vector<FileMetadata>& Files(int level) const noexcept {
    return levels_[static_cast<size_t>(level)];
  }
  std::vector<FileMetadata>& MutableFiles(int level) noexcept {
    return levels_[static_cast<size_t>(level)];
  }

  uint64_t LevelBytes(int level) const noexcept;

  // Point lookup across L0..L_{max-1} respecting InternalKey snapshot semantics.
  Status Get(const ReadOptions& options, const LookupKey& key,
             std::string* value, bool* found, bool* deleted,
             std::atomic<uint64_t>* bloom_rejects) const;

  // Collect overlapping files at `level` whose user_key range intersects [begin, end].
  void GetOverlappingInputs(int level, const Slice& begin_user_key,
                            const Slice& end_user_key,
                            std::vector<FileMetadata>* inputs) const;

  // Returns true if any level strictly below `level` overlaps [begin, end].
  bool OverlapInLowerLevels(int level, const Slice& begin_user_key,
                            const Slice& end_user_key) const;

  // Append iterators for all levels into *iters.
  void AddIterators(const ReadOptions& options,
                    std::vector<std::unique_ptr<Iterator>>* iters) const;

 private:
  std::vector<std::vector<FileMetadata>> levels_;
};

// Serializable MANIFEST delta recording SSTable additions/deletions and metadata.
class VersionEdit {
 public:
  void Clear();

  void SetLogNumber(uint64_t num) {
    has_log_number_ = true;
    log_number_ = num;
  }
  void SetNextFileNumber(uint64_t num) {
    has_next_file_number_ = true;
    next_file_number_ = num;
  }
  void SetLastSequence(SequenceNumber seq) {
    has_last_sequence_ = true;
    last_sequence_ = seq;
  }
  void AddFile(int level, const FileMetadata& meta) {
    new_files_.emplace_back(level, meta);
  }
  void RemoveFile(int level, uint64_t file_number) {
    deleted_files_.emplace(level, file_number);
  }

  void EncodeTo(std::string* dst) const;
  Status DecodeFrom(const Slice& src);

  bool has_log_number_ = false;
  uint64_t log_number_ = 0;
  bool has_next_file_number_ = false;
  uint64_t next_file_number_ = 0;
  bool has_last_sequence_ = false;
  SequenceNumber last_sequence_ = 0;

  std::set<std::pair<int, uint64_t>> deleted_files_;
  std::vector<std::pair<int, FileMetadata>> new_files_;
};

// Describes a single compaction task from `level` into `level + 1`.
struct CompactionTask {
  int level = 0;
  std::vector<FileMetadata> inputs[2];  // inputs[0]: level, inputs[1]: level + 1
  std::shared_ptr<const Version> input_version;
  bool is_bottommost = false;

  uint64_t TotalInputBytes() const noexcept {
    uint64_t sum = 0;
    for (const auto& f : inputs[0]) sum += f.file_size;
    for (const auto& f : inputs[1]) sum += f.file_size;
    return sum;
  }
};

// Filename builders for DB artifacts.
std::string TableFileName(const std::string& db_path, uint64_t number);
std::string WalFileName(const std::string& db_path, uint64_t number);
std::string ManifestFileName(const std::string& db_path, uint64_t number);
std::string CurrentFileName(const std::string& db_path);

// Manages LSM Versions, MANIFEST persistence, file numbering, and compaction picking.
class VersionSet {
 public:
  VersionSet(const std::string& db_path, const Options& options,
             std::shared_ptr<ShardedLRUCache> block_cache);

  // Initialize a fresh database manifest & CURRENT pointer.
  Status InitNewDB();

  // Recover existing LSM state from CURRENT + MANIFEST.
  Status Recover();

  // Install the recovered snapshot only after every active WAL has validated.
  Status StartManifest();

  // Persist a VersionEdit to MANIFEST and atomically install a new Version.
  Status LogAndApply(VersionEdit* edit);

  std::shared_ptr<const Version> Current() const noexcept { return current_; }

  uint64_t NewFileNumber() noexcept { return next_file_number_++; }
  uint64_t NextFileNumber() const noexcept { return next_file_number_; }
  uint64_t LogNumber() const noexcept { return log_number_; }
  uint64_t ManifestFileNumber() const noexcept { return manifest_file_number_; }
  SequenceNumber LastSequence() const noexcept { return last_sequence_; }
  void SetLastSequence(SequenceNumber s) noexcept { last_sequence_ = s; }

  uint64_t MaxBytesForLevel(int level) const noexcept;
  bool NeedsCompaction() const noexcept;
  std::unique_ptr<CompactionTask> PickCompaction() const;
  std::unique_ptr<CompactionTask> PickCompactionForLevel(int level) const;

  // Set of all SSTable file numbers currently referenced by the active Version.
  std::set<uint64_t> LiveFileNumbers() const;

  const std::string& db_path() const noexcept { return db_path_; }
  const Options& options() const noexcept { return options_; }
  std::shared_ptr<ShardedLRUCache> block_cache() const noexcept { return block_cache_; }

 private:
  Status WriteSnapshotToManifest(wal::Writer* log);

  std::string db_path_;
  Options options_;
  std::shared_ptr<ShardedLRUCache> block_cache_;

  uint64_t next_file_number_ = 2;
  uint64_t manifest_file_number_ = 1;
  uint64_t log_number_ = 0;
  SequenceNumber last_sequence_ = 0;

  std::shared_ptr<Version> current_;
  std::unique_ptr<wal::Writer> manifest_writer_;
};

// Concatenating iterator over a sorted, non-overlapping list of SSTables (L1+).
std::unique_ptr<Iterator> NewLevelFileIterator(
    const ReadOptions& options, std::vector<FileMetadata> files);

}  // namespace kestreldb
