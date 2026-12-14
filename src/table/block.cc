#include "table/block.h"

#include <cassert>

#include "db/internal_key.h"
#include "util/coding.h"

namespace kestreldb {

namespace {

inline const char* DecodeEntry(const char* p, const char* limit,
                               uint32_t* shared, uint32_t* non_shared,
                               uint32_t* value_length) noexcept {
  if (limit - p < 3) return nullptr;
  p = coding::GetVarint32Ptr(p, limit, shared);
  if (!p) return nullptr;
  p = coding::GetVarint32Ptr(p, limit, non_shared);
  if (!p) return nullptr;
  p = coding::GetVarint32Ptr(p, limit, value_length);
  if (!p) return nullptr;
  if (static_cast<uint64_t>(limit - p) < static_cast<uint64_t>(*non_shared) + *value_length) {
    return nullptr;
  }
  return p;
}

class BlockIterator : public Iterator {
 public:
  BlockIterator(std::shared_ptr<const std::string> owner, const char* data,
                uint32_t restarts_offset, uint32_t num_restarts,
                bool use_internal_comparator)
      : owner_(std::move(owner)),
        data_(data),
        restarts_(restarts_offset),
        num_restarts_(num_restarts),
        use_internal_comparator_(use_internal_comparator),
        current_(restarts_offset),
        restart_index_(num_restarts) {}

  bool Valid() const override { return current_ < restarts_; }

  Status status() const override { return status_; }

  Slice key() const override {
    assert(Valid());
    return Slice(key_);
  }

  Slice value() const override {
    assert(Valid());
    return value_;
  }

  void Next() override {
    assert(Valid());
    ParseNextKey();
  }

  void Prev() override {
    assert(Valid());
    const uint32_t original = current_;
    while (GetRestartPoint(restart_index_) >= original) {
      if (restart_index_ == 0) {
        current_ = restarts_;
        restart_index_ = num_restarts_;
        return;
      }
      --restart_index_;
    }

    SeekToRestartPoint(restart_index_);
    do {
      // Advance until the entry immediately preceding original.
    } while (ParseNextKey() && NextEntryOffset() < original);
  }

  void Seek(const Slice& target) override {
    uint32_t left = 0;
    uint32_t right = num_restarts_ - 1;

    while (left < right) {
      const uint32_t mid = (left + right + 1) / 2;
      const uint32_t region_offset = GetRestartPoint(mid);
      if (region_offset >= restarts_) {
        CorruptionError();
        return;
      }
      uint32_t shared = 0, non_shared = 0, value_len = 0;
      const char* key_ptr = DecodeEntry(data_ + region_offset, data_ + restarts_,
                                        &shared, &non_shared, &value_len);
      if (!key_ptr || shared != 0) {
        CorruptionError();
        return;
      }
      Slice mid_key(key_ptr, non_shared);
      if (Compare(mid_key, target) < 0) {
        left = mid;
      } else {
        right = mid - 1;
      }
    }

    SeekToRestartPoint(left);
    while (true) {
      if (!ParseNextKey()) return;
      if (Compare(key_, target) >= 0) return;
    }
  }

  void SeekToFirst() override {
    SeekToRestartPoint(0);
    ParseNextKey();
  }

  void SeekToLast() override {
    SeekToRestartPoint(num_restarts_ - 1);
    while (ParseNextKey() && NextEntryOffset() < restarts_) {
      // Keep scanning to last entry in final restart region.
    }
  }

 private:
  int Compare(const Slice& a, const Slice& b) const noexcept {
    return use_internal_comparator_ ? InternalKeyComparator::Compare(a, b)
                                    : a.compare(b);
  }

  uint32_t NextEntryOffset() const noexcept {
    return static_cast<uint32_t>((value_.data() + value_.size()) - data_);
  }

  uint32_t GetRestartPoint(uint32_t index) const noexcept {
    assert(index < num_restarts_);
    return coding::DecodeFixed32(data_ + restarts_ + index * sizeof(uint32_t));
  }

  void SeekToRestartPoint(uint32_t index) {
    key_.clear();
    restart_index_ = index;
    const uint32_t offset = GetRestartPoint(index);
    if (offset >= restarts_ && (offset != 0 || restarts_ != 0)) {
      CorruptionError();
      value_ = Slice(data_ + restarts_, 0);
      return;
    }
    value_ = Slice(data_ + offset, 0);
  }

  void CorruptionError() {
    current_ = restarts_;
    restart_index_ = num_restarts_;
    status_ = Status::Corruption("Corrupted entry in SSTable block");
    key_.clear();
    value_.clear();
  }

  bool ParseNextKey() {
    current_ = NextEntryOffset();
    const char* p = data_ + current_;
    const char* limit = data_ + restarts_;
    if (p >= limit) {
      current_ = restarts_;
      restart_index_ = num_restarts_;
      return false;
    }

    uint32_t shared = 0, non_shared = 0, value_len = 0;
    p = DecodeEntry(p, limit, &shared, &non_shared, &value_len);
    if (!p || key_.size() < shared) {
      CorruptionError();
      return false;
    }

    key_.resize(shared);
    key_.append(p, non_shared);
    value_ = Slice(p + non_shared, value_len);

    while (restart_index_ + 1 < num_restarts_ &&
           GetRestartPoint(restart_index_ + 1) < current_) {
      ++restart_index_;
    }
    return true;
  }

  std::shared_ptr<const std::string> owner_;
  const char* data_;
  uint32_t restarts_;
  uint32_t num_restarts_;
  bool use_internal_comparator_;

  uint32_t current_;
  uint32_t restart_index_;
  std::string key_;
  Slice value_;
  Status status_;
};

class EmptyIterator : public Iterator {
 public:
  explicit EmptyIterator(Status s) : status_(std::move(s)) {}
  bool Valid() const override { return false; }
  void SeekToFirst() override {}
  void SeekToLast() override {}
  void Seek(const Slice&) override {}
  void Next() override {}
  void Prev() override {}
  Slice key() const override { return Slice(); }
  Slice value() const override { return Slice(); }
  Status status() const override { return status_; }

 private:
  Status status_;
};

}  // namespace

Block::Block(std::shared_ptr<const std::string> contents)
    : contents_(std::move(contents)) {
  if (!contents_ || contents_->size() < sizeof(uint32_t) ||
      contents_->size() > UINT32_MAX) {
    valid_ = false;
    return;
  }
  data_ = contents_->data();
  size_ = contents_->size();
  const uint32_t max_restarts_allowed =
      static_cast<uint32_t>((size_ - sizeof(uint32_t)) / sizeof(uint32_t));
  const uint32_t num_restarts = NumRestarts();
  if (num_restarts == 0 || num_restarts > max_restarts_allowed) {
    valid_ = false;
    return;
  }
  restart_offset_ =
      static_cast<uint32_t>(size_ - (1 + num_restarts) * sizeof(uint32_t));
  valid_ = true;
}

uint32_t Block::NumRestarts() const noexcept {
  return coding::DecodeFixed32(data_ + size_ - sizeof(uint32_t));
}

std::unique_ptr<Iterator> Block::NewIterator(bool use_internal_comparator) const {
  if (!valid_) {
    return std::make_unique<EmptyIterator>(Status::Corruption("Invalid SSTable block"));
  }
  if (NumRestarts() == 0) {
    return std::make_unique<EmptyIterator>(Status::OK());
  }
  return std::make_unique<BlockIterator>(contents_, data_, restart_offset_,
                                         NumRestarts(), use_internal_comparator);
}

}  // namespace kestreldb
