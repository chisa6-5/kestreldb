#pragma once

#include <cstdint>
#include <string>

#include "kestreldb/slice.h"
#include "kestreldb/status.h"

namespace kestreldb {

// Magic bytes identifying a KestrelDB v1 SSTable ("KESTREL1").
constexpr uint64_t kTableMagicNumber = 0x4B45535452454C31ULL;

// Per-block trailer: 1 byte compression type + 4 byte masked CRC32C.
constexpr size_t kBlockTrailerSize = 5;

class BlockHandle {
 public:
  static constexpr size_t kMaxEncodedLength = 10 + 10;

  BlockHandle() noexcept : offset_(0), size_(0) {}
  BlockHandle(uint64_t offset, uint64_t size) noexcept
      : offset_(offset), size_(size) {}

  uint64_t offset() const noexcept { return offset_; }
  uint64_t size() const noexcept { return size_; }
  void set_offset(uint64_t offset) noexcept { offset_ = offset; }
  void set_size(uint64_t size) noexcept { size_ = size; }

  void EncodeTo(std::string* dst) const;
  Status DecodeFrom(Slice* input);

 private:
  uint64_t offset_;
  uint64_t size_;
};

// Fixed-size 48-byte footer located at the end of every SSTable file.
class Footer {
 public:
  static constexpr size_t kEncodedLength = 2 * BlockHandle::kMaxEncodedLength + 8;

  const BlockHandle& filter_handle() const noexcept { return filter_handle_; }
  const BlockHandle& index_handle() const noexcept { return index_handle_; }

  void set_filter_handle(const BlockHandle& h) noexcept { filter_handle_ = h; }
  void set_index_handle(const BlockHandle& h) noexcept { index_handle_ = h; }

  void EncodeTo(std::string* dst) const;
  Status DecodeFrom(Slice* input);

 private:
  BlockHandle filter_handle_;
  BlockHandle index_handle_;
};

}  // namespace kestreldb
