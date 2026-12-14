#include "table/format.h"

#include "util/coding.h"

namespace kestreldb {

void BlockHandle::EncodeTo(std::string* dst) const {
  coding::PutVarint64(dst, offset_);
  coding::PutVarint64(dst, size_);
}

Status BlockHandle::DecodeFrom(Slice* input) {
  if (coding::GetVarint64(input, &offset_) && coding::GetVarint64(input, &size_)) {
    return Status::OK();
  }
  return Status::Corruption("Invalid BlockHandle encoding");
}

void Footer::EncodeTo(std::string* dst) const {
  const size_t orig_size = dst->size();
  filter_handle_.EncodeTo(dst);
  index_handle_.EncodeTo(dst);
  dst->resize(orig_size + 2 * BlockHandle::kMaxEncodedLength, 0);
  coding::PutFixed64(dst, kTableMagicNumber);
}

Status Footer::DecodeFrom(Slice* input) {
  if (input->size() < kEncodedLength) {
    return Status::Corruption("SSTable footer truncated");
  }
  const char* magic_ptr = input->data() + kEncodedLength - 8;
  const uint64_t magic = coding::DecodeFixed64(magic_ptr);
  if (magic != kTableMagicNumber) {
    return Status::Corruption("Not a KestrelDB SSTable (bad magic number)");
  }

  Slice body(input->data(), kEncodedLength - 8);
  Status s = filter_handle_.DecodeFrom(&body);
  if (s.ok()) {
    s = index_handle_.DecodeFrom(&body);
  }
  if (s.ok()) {
    input->remove_prefix(kEncodedLength);
  }
  return s;
}

}  // namespace kestreldb
