#include "db/memtable.h"

#include <cassert>
#include <cstring>

#include "util/coding.h"

namespace kestreldb {

namespace {

inline const char* DecodeVarint32Fast(const char* p, uint32_t* value) noexcept {
  uint32_t result = 0;
  for (uint32_t shift = 0; shift <= 28; shift += 7) {
    uint32_t byte = static_cast<uint8_t>(*p++);
    if (byte & 128U) {
      result |= ((byte & 127U) << shift);
    } else {
      result |= (byte << shift);
      *value = result;
      return p;
    }
  }
  return nullptr;
}

inline Slice GetLengthPrefixedSlicePtr(const char* data) noexcept {
  uint32_t len = 0;
  const char* p = DecodeVarint32Fast(data, &len);
  return Slice(p, len);
}

class MemTableIterator : public Iterator {
 public:
  explicit MemTableIterator(std::shared_ptr<const MemTable> owner,
                            const SkipList<const char*, MemTable::KeyComparator>* table)
      : owner_(std::move(owner)), iter_(table) {}

  bool Valid() const override { return iter_.Valid(); }

  void Seek(const Slice& k) override {
    tmp_.clear();
    coding::PutLengthPrefixedSlice(&tmp_, k);
    iter_.Seek(tmp_.data());
  }

  void SeekToFirst() override { iter_.SeekToFirst(); }
  void SeekToLast() override { iter_.SeekToLast(); }
  void Next() override { iter_.Next(); }
  void Prev() override { iter_.Prev(); }

  Slice key() const override { return GetLengthPrefixedSlicePtr(iter_.key()); }

  Slice value() const override {
    Slice key_slice = GetLengthPrefixedSlicePtr(iter_.key());
    return GetLengthPrefixedSlicePtr(key_slice.data() + key_slice.size());
  }

  Status status() const override { return Status::OK(); }

 private:
  std::shared_ptr<const MemTable> owner_;
  SkipList<const char*, MemTable::KeyComparator>::Iterator iter_;
  std::string tmp_;
};

}  // namespace

int MemTable::KeyComparator::operator()(const char* aptr, const char* bptr) const noexcept {
  Slice a = GetLengthPrefixedSlicePtr(aptr);
  Slice b = GetLengthPrefixedSlicePtr(bptr);
  return InternalKeyComparator::Compare(a, b);
}

MemTable::MemTable() : table_(KeyComparator{}, &arena_) {}

void MemTable::Add(SequenceNumber seq, ValueType type, const Slice& key,
                   const Slice& value) {
  const size_t key_size = key.size();
  const size_t val_size = value.size();
  const size_t internal_key_size = key_size + 8;

  char key_len_buf[5];
  char* key_len_end =
      coding::EncodeVarint32(key_len_buf, static_cast<uint32_t>(internal_key_size));
  const size_t key_len_bytes = static_cast<size_t>(key_len_end - key_len_buf);

  char val_len_buf[5];
  char* val_len_end =
      coding::EncodeVarint32(val_len_buf, static_cast<uint32_t>(val_size));
  const size_t val_len_bytes = static_cast<size_t>(val_len_end - val_len_buf);

  const size_t encoded_len =
      key_len_bytes + internal_key_size + val_len_bytes + val_size;
  char* buf = arena_.Allocate(encoded_len);
  char* p = buf;

  std::memcpy(p, key_len_buf, key_len_bytes);
  p += key_len_bytes;
  if (key_size > 0) std::memcpy(p, key.data(), key_size);
  p += key_size;
  coding::EncodeFixed64(p, PackSequenceAndType(seq, type));
  p += 8;

  std::memcpy(p, val_len_buf, val_len_bytes);
  p += val_len_bytes;
  if (val_size > 0) std::memcpy(p, value.data(), val_size);
  p += val_size;

  assert(static_cast<size_t>(p - buf) == encoded_len);
  table_.Insert(buf);
  entry_count_.fetch_add(1, std::memory_order_relaxed);
}

bool MemTable::Get(const LookupKey& key, std::string* value, bool* deleted,
                   SequenceNumber* sequence) const {
  *deleted = false;
  std::string encoded_key;
  coding::PutLengthPrefixedSlice(&encoded_key, key.internal_key());

  Table::Iterator iter(&table_);
  iter.Seek(encoded_key.data());
  if (!iter.Valid()) return false;

  const char* entry = iter.key();
  uint32_t key_length = 0;
  const char* key_ptr = coding::GetVarint32Ptr(entry, entry + 5, &key_length);
  if (!key_ptr || key_length < 8) return false;

  Slice found_user_key(key_ptr, key_length - 8);
  if (found_user_key != key.user_key()) {
    return false;
  }

  const uint64_t tag = coding::DecodeFixed64(key_ptr + key_length - 8);
  if (sequence) *sequence = tag >> 8;
  const auto type = static_cast<ValueType>(tag & 0xFFU);
  if (type == kTypeDeletion) {
    *deleted = true;
    return true;
  }

  Slice v = GetLengthPrefixedSlicePtr(key_ptr + key_length);
  value->assign(v.data(), v.size());
  return true;
}

std::unique_ptr<Iterator> MemTable::NewIterator() const {
  return std::make_unique<MemTableIterator>(shared_from_this(), &table_);
}

}  // namespace kestreldb
