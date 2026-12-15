#include "table/table_builder.h"

#include <cassert>
#include <filesystem>

#include "db/internal_key.h"
#include "util/bloom.h"
#include "util/coding.h"
#include "util/compression.h"
#include "util/crc32c.h"
#include "util/env.h"

namespace kestreldb {

TableBuilder::TableBuilder(const Options& options, const std::string& file_path)
    : options_(options),
      file_path_(file_path),
      data_block_(options.block_restart_interval),
      index_block_(1) {
  file_ = env::OpenFile(env::NativePath(file_path_), env::FileMode::kWrite);
  if (!file_) {
    status_ = Status::IOError("Failed to create SSTable: " + file_path_);
  }
}

TableBuilder::~TableBuilder() {
  if (file_) {
    std::fclose(file_);
    file_ = nullptr;
  }
}

void TableBuilder::Add(const Slice& internal_key, const Slice& value) {
  if (!status_.ok() || closed_) return;

  if (num_entries_ == 0) {
    smallest_key_ = internal_key.ToString();
  }

  if (pending_index_entry_) {
    assert(data_block_.empty());
    std::string handle_encoding;
    pending_handle_.EncodeTo(&handle_encoding);
    index_block_.Add(last_key_, handle_encoding);
    pending_index_entry_ = false;
  }

  // Record unique user keys for the Bloom filter.
  if (options_.bloom_bits_per_key > 0) {
    Slice ukey = ExtractUserKey(internal_key);
    if (filter_user_keys_.empty() || ukey != Slice(last_user_key_)) {
      last_user_key_ = ukey.ToString();
      filter_user_keys_.push_back(last_user_key_);
    }
  }

  last_key_ = internal_key.ToString();
  largest_key_ = last_key_;
  ++num_entries_;
  data_block_.Add(internal_key, value);

  if (data_block_.CurrentSizeEstimate() >= options_.block_size) {
    FlushDataBlock();
  }
}

void TableBuilder::FlushDataBlock() {
  if (!status_.ok() || data_block_.empty()) return;
  WriteBlock(&data_block_, &pending_handle_, true);
  if (status_.ok()) {
    pending_index_entry_ = true;
  }
}

void TableBuilder::WriteBlock(BlockBuilder* block, BlockHandle* handle,
                              bool allow_compression) {
  Slice raw = block->Finish();
  Slice contents = raw;
  CompressionType type = CompressionType::kNone;
  std::string compressed;

  if (allow_compression && options_.compression == CompressionType::kFastLZ) {
    if (compression::CompressFastLZ(raw, &compressed) &&
        compressed.size() < raw.size() - (raw.size() / 8)) {
      contents = Slice(compressed);
      type = CompressionType::kFastLZ;
    }
  }

  WriteRawBlock(contents, type, handle);
  block->Reset();
}

void TableBuilder::WriteRawBlock(const Slice& block_contents, CompressionType type,
                                 BlockHandle* handle) {
  handle->set_offset(offset_);
  handle->set_size(block_contents.size());

  if (!block_contents.empty()) {
    if (std::fwrite(block_contents.data(), 1, block_contents.size(), file_) !=
        block_contents.size()) {
      status_ = Status::IOError("Failed to write SSTable block");
      return;
    }
  }

  char trailer[kBlockTrailerSize];
  trailer[0] = static_cast<char>(type);
  uint32_t crc = crc32c::Value(block_contents.data(), block_contents.size());
  crc = crc32c::Extend(crc, trailer, 1);
  coding::EncodeFixed32(trailer + 1, crc32c::Mask(crc));

  if (std::fwrite(trailer, 1, kBlockTrailerSize, file_) != kBlockTrailerSize) {
    status_ = Status::IOError("Failed to write SSTable block trailer");
    return;
  }

  offset_ += block_contents.size() + kBlockTrailerSize;
}

Status TableBuilder::Finish() {
  if (closed_) return status_;
  FlushDataBlock();
  closed_ = true;

  BlockHandle filter_handle;
  BlockHandle index_handle;

  // Write Bloom filter block (if enabled and non-empty).
  if (status_.ok() && options_.bloom_bits_per_key > 0 && !filter_user_keys_.empty()) {
    BloomFilter bloom(options_.bloom_bits_per_key);
    std::string filter_bytes;
    bloom.CreateFilter(filter_user_keys_, &filter_bytes);
    WriteRawBlock(Slice(filter_bytes), CompressionType::kNone, &filter_handle);
  }

  // Write final pending index entry and Index block.
  if (status_.ok()) {
    if (pending_index_entry_) {
      std::string handle_encoding;
      pending_handle_.EncodeTo(&handle_encoding);
      index_block_.Add(last_key_, handle_encoding);
      pending_index_entry_ = false;
    }
    WriteBlock(&index_block_, &index_handle, false);
  }

  // Write 48-byte fixed Footer.
  if (status_.ok()) {
    Footer footer;
    footer.set_filter_handle(filter_handle);
    footer.set_index_handle(index_handle);
    std::string footer_encoding;
    footer.EncodeTo(&footer_encoding);
    if (std::fwrite(footer_encoding.data(), 1, footer_encoding.size(), file_) !=
        footer_encoding.size()) {
      status_ = Status::IOError("Failed to write SSTable footer");
    } else {
      offset_ += footer_encoding.size();
    }
  }

  if (status_.ok()) {
    status_ = env::SyncFile(file_);
  }
  if (file_) {
    std::fclose(file_);
    file_ = nullptr;
  }
  return status_;
}

void TableBuilder::Abandon() {
  closed_ = true;
  if (file_) {
    std::fclose(file_);
    file_ = nullptr;
  }
  std::error_code ec;
  std::filesystem::remove(env::NativePath(file_path_), ec);
}

}  // namespace kestreldb
