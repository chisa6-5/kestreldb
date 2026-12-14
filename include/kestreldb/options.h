#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "kestreldb/diagnostics.h"

namespace kestreldb {

class Snapshot;

enum class CompressionType : uint8_t {
  kNone = 0,
  kFastLZ = 1,  // Built-in zero-dependency LZ77 block compression
};

struct Options {
  // Create the database directory and manifest if missing.
  bool create_if_missing = true;

  // Fail Open() if the database already exists.
  bool error_if_exists = false;

  // Verify CRC32C checksums on every SSTable block read.
  bool paranoid_checks = true;

  // MemTable flush threshold in bytes (default: 4 MiB).
  size_t write_buffer_size = 4 * 1024 * 1024;

  // Target uncompressed SSTable data block size (default: 4 KiB).
  size_t block_size = 4096;

  // Number of keys between restart points for prefix compression.
  int block_restart_interval = 16;

  // Target SSTable file size for L1+ compaction outputs (default: 2 MiB).
  size_t max_file_size = 2 * 1024 * 1024;

  // Sharded LRU block cache capacity in bytes (default: 16 MiB, 0 disables).
  size_t block_cache_size = 16 * 1024 * 1024;

  // Number of shards in the LRU block cache (must be power of two).
  size_t block_cache_shards = 16;

  // Bits per key for per-SSTable Bloom filters (0 disables Bloom filters).
  // 10 bits/key yields ~0.82% false positive rate.
  int bloom_bits_per_key = 10;

  // Number of L0 files triggering compaction into L1.
  int l0_compaction_trigger = 4;

  // Maximum number of LSM levels (L0 .. max_levels - 1).
  int max_levels = 7;

  // Base byte budget for Level 1 (default: 10 MiB; Level k = base * 10^(k-1)).
  uint64_t l1_max_bytes = 10 * 1024 * 1024;

  // Block compression codec for SSTable data blocks.
  CompressionType compression = CompressionType::kFastLZ;

  // Enable background compaction & memtable flush thread.
  bool enable_background_compaction = true;
};

struct WriteOptions {
  // Flush and fsync the WAL before acknowledging the write.
  bool sync = false;

  // Disable WAL writes (higher throughput, no crash durability for buffered data).
  bool disable_wal = false;
};

struct ReadOptions {
  // Verify block CRC32C checksum on read.
  bool verify_checksums = true;

  // Populate the block cache with blocks read during this operation.
  bool fill_cache = true;

  // If non-null, read as of this MVCC point-in-time snapshot.
  const Snapshot* snapshot = nullptr;

  // Optional caller-owned output, reset by each Get(). Use a separate trace
  // per concurrent lookup. Iterators ignore this field.
  ReadTrace* trace = nullptr;
};

struct LevelStats {
  int level = 0;
  size_t num_files = 0;
  uint64_t total_bytes = 0;
};

struct DBStats {
  uint64_t memtable_bytes = 0;
  uint64_t imm_memtable_bytes = 0;
  uint64_t total_writes = 0;
  uint64_t total_reads = 0;
  uint64_t cache_hits = 0;
  uint64_t cache_misses = 0;
  uint64_t bloom_rejects = 0;
  uint64_t compactions_completed = 0;
  uint64_t bytes_compacted = 0;
  uint64_t flushes_completed = 0;
  uint64_t latest_sequence = 0;
  std::vector<LevelStats> levels;
  uint64_t memtable_entries = 0;
  uint64_t wal_bytes = 0;
  uint64_t active_snapshots = 0;
  uint64_t compaction_entries_dropped = 0;
};

}  // namespace kestreldb
