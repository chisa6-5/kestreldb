#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace kestreldb {

// A probe represents one actual lookup in memory or one candidate SSTable.
// A Bloom rejection never fetches a data block. "File" counts an engine file
// read, which the OS may satisfy from its page cache.
struct ReadProbe {
  enum class Source { kMemTable, kImmutable, kSSTable };
  enum class Result { kMiss, kBloomReject, kValue, kTombstone, kError };
  enum class Block { kNone, kCache, kFile };

  Source source = Source::kMemTable;
  int level = -1;
  uint64_t file_number = 0;
  Result result = Result::kMiss;
  Block block = Block::kNone;
  uint64_t block_offset = 0;
  uint64_t sequence = 0;  // Zero if no visible version was found.

  const char* ResultName() const {
    switch (result) {
      case Result::kMiss: return "miss";
      case Result::kBloomReject: return "bloom-reject";
      case Result::kValue: return "value";
      case Result::kTombstone: return "tombstone";
      case Result::kError: return "error";
    }
    return "unknown";
  }

  const char* BlockName() const {
    switch (block) {
      case Block::kNone: return "none";
      case Block::kCache: return "cache";
      case Block::kFile: return "file";
    }
    return "unknown";
  }
};

struct ReadTrace {
  uint64_t snapshot_sequence = 0;
  std::vector<ReadProbe> probes;  // In lookup order, stopping at the first match.
};

// A copy of file metadata. Bounds are inclusive user keys, without MVCC tags.
struct LiveFile {
  int level;
  uint64_t file_number;
  uint64_t size_bytes;
  std::string smallest_key;
  std::string largest_key;
};

}  // namespace kestreldb
