#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

#include "kestreldb/slice.h"
#include "kestreldb/status.h"

namespace kestreldb::wal {

constexpr size_t kBlockSize = 32768;  // 32 KiB WAL block framing
constexpr size_t kHeaderSize = 4 + 2 + 1;  // CRC32C (4) + length (2) + type (1)

enum RecordType : uint8_t {
  kZeroType = 0,
  kFullType = 1,
  kFirstType = 2,
  kMiddleType = 3,
  kLastType = 4,
};

// Block-framed, CRC32C-protected Write-Ahead Log writer (also used for MANIFEST).
class Writer {
 public:
  Writer() = default;
  ~Writer();

  Writer(const Writer&) = delete;
  Writer& operator=(const Writer&) = delete;

  Status Open(const std::string& path, bool append = false);
  Status AddRecord(const Slice& slice);
  Status Sync();
  void Close();

  uint64_t FileSize() const noexcept { return file_size_; }

 private:
  Status EmitPhysicalRecord(RecordType type, const char* ptr, size_t length);

  FILE* file_ = nullptr;
  size_t block_offset_ = 0;
  uint64_t file_size_ = 0;
};

// Block-framed WAL reader with CRC32C verification and torn-tail tolerance.
class Reader {
 public:
  Reader() = default;
  ~Reader();

  Reader(const Reader&) = delete;
  Reader& operator=(const Reader&) = delete;

  Status Open(const std::string& path);

  // Read next complete logical record into *record.
  // Returns true if a record was read, false on clean EOF or truncated tail.
  // Check status() afterwards for I/O errors and corrupt complete records.
  bool ReadRecord(std::string* record);

  Status status() const { return status_; }
  uint64_t CorruptedRecords() const noexcept { return corrupted_records_; }

 private:
  enum PhysicalResult {
    kEof = 256,
    kBadRecord = 257,
  };

  unsigned int ReadPhysicalRecord(Slice* result);

  FILE* file_ = nullptr;
  char backing_store_[kBlockSize];
  Slice buffer_;
  bool eof_ = false;
  Status status_;
  uint64_t corrupted_records_ = 0;
};

}  // namespace kestreldb::wal
