#include "db/wal.h"

#include <algorithm>
#include <cassert>
#include <cstring>

#include "util/coding.h"
#include "util/crc32c.h"
#include "util/env.h"

namespace kestreldb::wal {

Writer::~Writer() { Close(); }

Status Writer::Open(const std::string& path, bool append) {
  Close();
  file_ = std::fopen(path.c_str(), append ? "ab" : "wb");
  if (!file_) {
    return Status::IOError("Failed to open WAL for writing: " + path);
  }
  if (append) {
    std::fseek(file_, 0, SEEK_END);
    long pos = std::ftell(file_);
    file_size_ = (pos > 0) ? static_cast<uint64_t>(pos) : 0;
    block_offset_ = static_cast<size_t>(file_size_ % kBlockSize);
  } else {
    file_size_ = 0;
    block_offset_ = 0;
  }
  return Status::OK();
}

void Writer::Close() {
  if (file_) {
    std::fflush(file_);
    std::fclose(file_);
    file_ = nullptr;
  }
}

Status Writer::Sync() {
  if (!file_) return Status::OK();
  return env::SyncFile(file_);
}

Status Writer::AddRecord(const Slice& slice) {
  if (!file_) return Status::IOError("WAL writer is not open");

  const char* ptr = slice.data();
  size_t left = slice.size();
  bool begin = true;

  do {
    const size_t leftover = kBlockSize - block_offset_;
    if (leftover < kHeaderSize) {
      if (leftover > 0) {
        static const char kZeros[kHeaderSize] = {0};
        if (std::fwrite(kZeros, 1, leftover, file_) != leftover) {
          return Status::IOError("Failed to pad WAL block");
        }
        file_size_ += leftover;
      }
      block_offset_ = 0;
    }

    const size_t avail = kBlockSize - block_offset_ - kHeaderSize;
    const size_t fragment_length = std::min(left, avail);
    const bool end = (left == fragment_length);

    RecordType type;
    if (begin && end) {
      type = kFullType;
    } else if (begin) {
      type = kFirstType;
    } else if (end) {
      type = kLastType;
    } else {
      type = kMiddleType;
    }

    Status s = EmitPhysicalRecord(type, ptr, fragment_length);
    if (!s.ok()) return s;

    ptr += fragment_length;
    left -= fragment_length;
    begin = false;
  } while (left > 0);

  return Status::OK();
}

Status Writer::EmitPhysicalRecord(RecordType type, const char* ptr, size_t length) {
  assert(length <= 0xFFFF);
  assert(block_offset_ + kHeaderSize + length <= kBlockSize);

  char buf[kHeaderSize];
  buf[4] = static_cast<char>(length & 0xFF);
  buf[5] = static_cast<char>((length >> 8) & 0xFF);
  buf[6] = static_cast<char>(type);

  uint32_t crc = crc32c::Value(buf + 6, 1);
  if (length > 0) {
    crc = crc32c::Extend(crc, ptr, length);
  }
  coding::EncodeFixed32(buf, crc32c::Mask(crc));

  if (std::fwrite(buf, 1, kHeaderSize, file_) != kHeaderSize) {
    return Status::IOError("Failed to write WAL record header");
  }
  if (length > 0 && std::fwrite(ptr, 1, length, file_) != length) {
    return Status::IOError("Failed to write WAL record payload");
  }
  if (std::fflush(file_) != 0) {
    return Status::IOError("Failed to flush WAL record");
  }

  block_offset_ += kHeaderSize + length;
  file_size_ += kHeaderSize + length;
  return Status::OK();
}

Reader::~Reader() {
  if (file_) {
    std::fclose(file_);
    file_ = nullptr;
  }
}

Status Reader::Open(const std::string& path) {
  if (file_) {
    std::fclose(file_);
    file_ = nullptr;
  }
  file_ = std::fopen(path.c_str(), "rb");
  if (!file_) {
    return Status::IOError("Failed to open WAL for reading: " + path);
  }
  buffer_.clear();
  eof_ = false;
  status_ = Status::OK();
  corrupted_records_ = 0;
  return Status::OK();
}

bool Reader::ReadRecord(std::string* record) {
  record->clear();
  if (!file_) return false;

  bool in_fragmented_record = false;
  Slice fragment;

  while (true) {
    const unsigned int record_type = ReadPhysicalRecord(&fragment);
    switch (record_type) {
      case kFullType:
        if (in_fragmented_record) {
          // Previous fragmented record was incomplete; discard and take this full one.
          ++corrupted_records_;
        }
        record->assign(fragment.data(), fragment.size());
        return true;

      case kFirstType:
        if (in_fragmented_record) {
          ++corrupted_records_;
        }
        record->assign(fragment.data(), fragment.size());
        in_fragmented_record = true;
        break;

      case kMiddleType:
        if (!in_fragmented_record) {
          ++corrupted_records_;
        } else {
          record->append(fragment.data(), fragment.size());
        }
        break;

      case kLastType:
        if (!in_fragmented_record) {
          ++corrupted_records_;
        } else {
          record->append(fragment.data(), fragment.size());
          return true;
        }
        break;

      case kEof:
        if (in_fragmented_record) {
          // Torn multi-fragment tail record at EOF — safely drop.
          record->clear();
        }
        return false;

      case kBadRecord:
        if (in_fragmented_record) {
          in_fragmented_record = false;
          record->clear();
        }
        ++corrupted_records_;
        break;

      default:
        in_fragmented_record = false;
        record->clear();
        ++corrupted_records_;
        break;
    }
  }
}

unsigned int Reader::ReadPhysicalRecord(Slice* result) {
  while (true) {
    if (buffer_.size() < kHeaderSize) {
      if (!eof_) {
        buffer_.clear();
        const size_t n = std::fread(backing_store_, 1, kBlockSize, file_);
        if (n < kBlockSize) {
          if (std::ferror(file_)) {
            status_ = Status::IOError("WAL read error");
            eof_ = true;
            return kEof;
          }
          eof_ = true;
        }
        if (n == 0) {
          return kEof;
        }
        buffer_ = Slice(backing_store_, n);
        continue;
      } else {
        buffer_.clear();
        return kEof;
      }
    }

    const char* header = buffer_.data();
    const uint32_t length =
        static_cast<uint32_t>(static_cast<uint8_t>(header[4])) |
        (static_cast<uint32_t>(static_cast<uint8_t>(header[5])) << 8);
    const uint8_t type = static_cast<uint8_t>(header[6]);

    if (kHeaderSize + length > buffer_.size()) {
      buffer_.clear();
      if (!eof_) {
        return kBadRecord;
      }
      // Truncated tail record on crash.
      return kEof;
    }

    if (type == kZeroType && length == 0) {
      buffer_.clear();
      return kBadRecord;
    }

    const uint32_t expected_crc = crc32c::Unmask(coding::DecodeFixed32(header));
    const uint32_t actual_crc = crc32c::Value(header + 6, 1 + length);
    if (actual_crc != expected_crc) {
      buffer_.clear();
      return kBadRecord;
    }

    buffer_.remove_prefix(kHeaderSize + length);
    *result = Slice(header + kHeaderSize, length);
    return type;
  }
}

}  // namespace kestreldb::wal
