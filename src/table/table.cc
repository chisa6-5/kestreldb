#include "table/table.h"

#include <cassert>
#include <filesystem>

#include "db/internal_key.h"
#include "util/bloom.h"
#include "util/coding.h"
#include "util/compression.h"
#include "util/crc32c.h"
#include "util/env.h"

namespace kestreldb {

namespace {

class TwoLevelIterator : public Iterator {
 public:
  TwoLevelIterator(std::shared_ptr<const Table> table,
                   std::unique_ptr<Iterator> index_iter,
                   const ReadOptions& options)
      : table_(std::move(table)),
        index_iter_(std::move(index_iter)),
        options_(options) {}

  bool Valid() const override { return data_iter_ && data_iter_->Valid(); }

  Slice key() const override {
    assert(Valid());
    return data_iter_->key();
  }

  Slice value() const override {
    assert(Valid());
    return data_iter_->value();
  }

  Status status() const override {
    if (!index_iter_->status().ok()) return index_iter_->status();
    if (data_iter_ && !data_iter_->status().ok()) return data_iter_->status();
    return status_;
  }

  void Seek(const Slice& target) override {
    index_iter_->Seek(target);
    InitDataBlock();
    if (data_iter_) data_iter_->Seek(target);
    SkipEmptyDataBlocksForward();
  }

  void SeekToFirst() override {
    index_iter_->SeekToFirst();
    InitDataBlock();
    if (data_iter_) data_iter_->SeekToFirst();
    SkipEmptyDataBlocksForward();
  }

  void SeekToLast() override {
    index_iter_->SeekToLast();
    InitDataBlock();
    if (data_iter_) data_iter_->SeekToLast();
    SkipEmptyDataBlocksBackward();
  }

  void Next() override {
    assert(Valid());
    data_iter_->Next();
    SkipEmptyDataBlocksForward();
  }

  void Prev() override {
    assert(Valid());
    data_iter_->Prev();
    SkipEmptyDataBlocksBackward();
  }

 private:
  void SaveError(const Status& s) {
    if (status_.ok() && !s.ok()) status_ = s;
  }

  void SkipEmptyDataBlocksForward() {
    while (!data_iter_ || !data_iter_->Valid()) {
      if (data_iter_) SaveError(data_iter_->status());
      if (!status_.ok() || !index_iter_->Valid()) {
        data_iter_.reset();
        return;
      }
      index_iter_->Next();
      InitDataBlock();
      if (data_iter_) data_iter_->SeekToFirst();
    }
  }

  void SkipEmptyDataBlocksBackward() {
    while (!data_iter_ || !data_iter_->Valid()) {
      if (data_iter_) SaveError(data_iter_->status());
      if (!status_.ok() || !index_iter_->Valid()) {
        data_iter_.reset();
        return;
      }
      index_iter_->Prev();
      InitDataBlock();
      if (data_iter_) data_iter_->SeekToLast();
    }
  }

  void InitDataBlock() {
    if (!index_iter_->Valid()) {
      data_iter_.reset();
      data_block_handle_.clear();
      return;
    }

    Slice handle_value = index_iter_->value();
    if (data_iter_ && handle_value == Slice(data_block_handle_)) {
      return;
    }

    BlockHandle handle;
    Slice copy = handle_value;
    Status s = handle.DecodeFrom(&copy);
    if (!s.ok()) {
      SaveError(s);
      data_iter_.reset();
      return;
    }

    std::shared_ptr<const std::string> block_buf;
    s = table_->ReadBlock(options_, handle, &block_buf);
    if (!s.ok()) {
      SaveError(s);
      data_iter_.reset();
      return;
    }

    Block block(std::move(block_buf));
    data_block_handle_ = handle_value.ToString();
    data_iter_ = block.NewIterator(true);
  }

  std::shared_ptr<const Table> table_;
  std::unique_ptr<Iterator> index_iter_;
  std::unique_ptr<Iterator> data_iter_;
  ReadOptions options_;
  std::string data_block_handle_;
  Status status_;
};

}  // namespace

Table::Table(uint64_t file_number, uint64_t file_size, FILE* file,
             std::shared_ptr<ShardedLRUCache> block_cache)
    : file_number_(file_number),
      file_size_(file_size),
      file_(file),
      block_cache_(std::move(block_cache)) {}

Table::~Table() {
  if (file_) {
    std::fclose(file_);
    file_ = nullptr;
  }
}

Status Table::Open(const Options& options, uint64_t file_number,
                   const std::string& file_path,
                   std::shared_ptr<ShardedLRUCache> block_cache,
                   std::shared_ptr<Table>* table_out) {
  table_out->reset();
  std::error_code ec;
  const auto path = env::NativePath(file_path);
  const uint64_t file_size = std::filesystem::file_size(path, ec);
  if (ec || file_size < Footer::kEncodedLength) {
    return Status::Corruption("SSTable too short or unreadable: " + file_path);
  }

  FILE* f = env::OpenFile(path, env::FileMode::kRead);
  if (!f) {
    return Status::IOError("Failed to open SSTable: " + file_path);
  }

  char footer_space[Footer::kEncodedLength];
  if (!env::SeekFile(f, file_size - Footer::kEncodedLength) ||
      std::fread(footer_space, 1, Footer::kEncodedLength, f) != Footer::kEncodedLength) {
    std::fclose(f);
    return Status::IOError("Failed to read SSTable footer: " + file_path);
  }

  Slice footer_slice(footer_space, Footer::kEncodedLength);
  Footer footer;
  Status s = footer.DecodeFrom(&footer_slice);
  if (!s.ok()) {
    std::fclose(f);
    return s;
  }

  std::shared_ptr<Table> table(
      new Table(file_number, file_size, f, std::move(block_cache)));

  // Load Index Block.
  std::shared_ptr<const std::string> index_buf;
  s = table->ReadRawBlockFromDisk(footer.index_handle(), options.paranoid_checks,
                                  &index_buf);
  if (!s.ok()) return s;
  table->index_block_ = std::make_unique<Block>(std::move(index_buf));
  if (!table->index_block_->valid()) {
    return Status::Corruption("Corrupted SSTable index block");
  }

  // Load Bloom Filter Block if present.
  if (footer.filter_handle().size() > 0) {
    std::shared_ptr<const std::string> filter_buf;
    s = table->ReadRawBlockFromDisk(footer.filter_handle(), options.paranoid_checks,
                                    &filter_buf);
    if (!s.ok()) return s;
    table->filter_data_ = *filter_buf;
  }

  *table_out = std::move(table);
  return Status::OK();
}

Status Table::ReadRawBlockFromDisk(const BlockHandle& handle, bool verify_checksum,
                                   std::shared_ptr<const std::string>* out) const {
  const uint64_t limit = file_size_ - Footer::kEncodedLength;
  if (handle.offset() > limit || limit - handle.offset() < kBlockTrailerSize ||
      handle.size() > limit - handle.offset() - kBlockTrailerSize ||
      handle.size() > SIZE_MAX - kBlockTrailerSize) {
    return Status::Corruption("SSTable block handle out of file bounds");
  }

  const size_t n = static_cast<size_t>(handle.size());
  std::string raw(n + kBlockTrailerSize, '\0');
  {
    std::lock_guard<std::mutex> lock(file_mu_);
    if (!env::SeekFile(file_, handle.offset()) ||
        std::fread(raw.data(), 1, raw.size(), file_) != raw.size()) {
      return Status::IOError("Failed to read SSTable block");
    }
  }

  const char* data = raw.data();
  if (verify_checksum) {
    const uint32_t expected_crc = crc32c::Unmask(coding::DecodeFixed32(data + n + 1));
    const uint32_t actual_crc = crc32c::Value(data, n + 1);
    if (actual_crc != expected_crc) {
      return Status::Corruption("SSTable block CRC32C mismatch");
    }
  }

  const auto comp_type = static_cast<CompressionType>(static_cast<uint8_t>(data[n]));
  if (comp_type == CompressionType::kNone) {
    raw.resize(n);
    *out = std::make_shared<const std::string>(std::move(raw));
    return Status::OK();
  }
  if (comp_type == CompressionType::kFastLZ) {
    auto decompressed = std::make_shared<std::string>();
    if (!compression::DecompressFastLZ(Slice(data, n), decompressed.get())) {
      return Status::Corruption("Failed to decompress FastLZ SSTable block");
    }
    *out = std::move(decompressed);
    return Status::OK();
  }
  return Status::Corruption("Unknown SSTable block compression type");
}

Status Table::ReadBlock(const ReadOptions& options, const BlockHandle& handle,
                        std::shared_ptr<const std::string>* out,
                        ReadProbe* probe) const {
  if (probe) probe->block_offset = handle.offset();
  if (block_cache_) {
    auto cached = block_cache_->Get(file_number_, handle.offset());
    if (cached) {
      if (probe) probe->block = ReadProbe::Block::kCache;
      *out = std::move(cached);
      return Status::OK();
    }
  }

  if (probe) probe->block = ReadProbe::Block::kFile;
  Status s = ReadRawBlockFromDisk(handle, options.verify_checksums, out);
  if (s.ok() && block_cache_ && options.fill_cache && options.verify_checksums) {
    block_cache_->Put(file_number_, handle.offset(), *out);
  }
  return s;
}

Status Table::InternalGet(const ReadOptions& options, const Slice& internal_key,
                          std::string* value_out, bool* found, bool* deleted,
                          std::atomic<uint64_t>* bloom_rejects, ReadProbe* probe) const {
  *found = false;
  *deleted = false;

  // Step 1: Fast Bloom filter check before touching index or disk.
  if (!filter_data_.empty()) {
    Slice ukey = ExtractUserKey(internal_key);
    if (!BloomFilter::KeyMayMatch(ukey, Slice(filter_data_))) {
      if (probe) probe->result = ReadProbe::Result::kBloomReject;
      if (bloom_rejects) {
        bloom_rejects->fetch_add(1, std::memory_order_relaxed);
      }
      return Status::OK();
    }
  }

  // Step 2: Binary search Index block for the candidate Data block.
  auto iiter = index_block_->NewIterator(true);
  iiter->Seek(internal_key);
  if (!iiter->Valid()) {
    return iiter->status();
  }

  BlockHandle handle;
  Slice handle_val = iiter->value();
  Status s = handle.DecodeFrom(&handle_val);
  if (!s.ok()) return s;

  // Step 3: Fetch Data block (via Sharded LRU Block Cache or disk) and Seek.
  std::shared_ptr<const std::string> block_buf;
  s = ReadBlock(options, handle, &block_buf, probe);
  if (!s.ok()) return s;

  Block data_block(std::move(block_buf));
  auto diter = data_block.NewIterator(true);
  diter->Seek(internal_key);
  if (!diter->Valid()) {
    return diter->status();
  }

  ParsedInternalKey parsed;
  if (!ParseInternalKey(diter->key(), &parsed)) {
    return Status::Corruption("Corrupted internal key in SSTable");
  }

  if (parsed.user_key == ExtractUserKey(internal_key)) {
    *found = true;
    if (probe) {
      probe->sequence = parsed.sequence;
      probe->result = parsed.type == kTypeDeletion ? ReadProbe::Result::kTombstone
                                                   : ReadProbe::Result::kValue;
    }
    if (parsed.type == kTypeDeletion) {
      *deleted = true;
    } else {
      *value_out = diter->value().ToString();
    }
  }
  return Status::OK();
}

std::unique_ptr<Iterator> Table::NewIterator(const ReadOptions& options) const {
  return std::make_unique<TwoLevelIterator>(
      shared_from_this(), index_block_->NewIterator(true), options);
}

}  // namespace kestreldb
