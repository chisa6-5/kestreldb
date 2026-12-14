#include "util/coding.h"

#include <cstring>

namespace kestreldb::coding {

void EncodeFixed32(char* dst, uint32_t value) noexcept {
  auto* b = reinterpret_cast<uint8_t*>(dst);
  b[0] = static_cast<uint8_t>(value & 0xFFU);
  b[1] = static_cast<uint8_t>((value >> 8) & 0xFFU);
  b[2] = static_cast<uint8_t>((value >> 16) & 0xFFU);
  b[3] = static_cast<uint8_t>((value >> 24) & 0xFFU);
}

void EncodeFixed64(char* dst, uint64_t value) noexcept {
  auto* b = reinterpret_cast<uint8_t*>(dst);
  for (int i = 0; i < 8; ++i) {
    b[i] = static_cast<uint8_t>((value >> (i * 8)) & 0xFFU);
  }
}

uint32_t DecodeFixed32(const char* ptr) noexcept {
  const auto* b = reinterpret_cast<const uint8_t*>(ptr);
  return static_cast<uint32_t>(b[0]) |
         (static_cast<uint32_t>(b[1]) << 8) |
         (static_cast<uint32_t>(b[2]) << 16) |
         (static_cast<uint32_t>(b[3]) << 24);
}

uint64_t DecodeFixed64(const char* ptr) noexcept {
  const auto* b = reinterpret_cast<const uint8_t*>(ptr);
  uint64_t res = 0;
  for (int i = 0; i < 8; ++i) {
    res |= static_cast<uint64_t>(b[i]) << (i * 8);
  }
  return res;
}

void PutFixed32(std::string* dst, uint32_t value) {
  char buf[4];
  EncodeFixed32(buf, value);
  dst->append(buf, sizeof(buf));
}

void PutFixed64(std::string* dst, uint64_t value) {
  char buf[8];
  EncodeFixed64(buf, value);
  dst->append(buf, sizeof(buf));
}

char* EncodeVarint32(char* dst, uint32_t v) noexcept {
  auto* ptr = reinterpret_cast<uint8_t*>(dst);
  static constexpr uint32_t B = 128;
  while (v >= B) {
    *(ptr++) = static_cast<uint8_t>((v & (B - 1)) | B);
    v >>= 7;
  }
  *(ptr++) = static_cast<uint8_t>(v);
  return reinterpret_cast<char*>(ptr);
}

char* EncodeVarint64(char* dst, uint64_t v) noexcept {
  auto* ptr = reinterpret_cast<uint8_t*>(dst);
  static constexpr uint64_t B = 128;
  while (v >= B) {
    *(ptr++) = static_cast<uint8_t>((v & (B - 1)) | B);
    v >>= 7;
  }
  *(ptr++) = static_cast<uint8_t>(v);
  return reinterpret_cast<char*>(ptr);
}

void PutVarint32(std::string* dst, uint32_t value) {
  char buf[5];
  char* ptr = EncodeVarint32(buf, value);
  dst->append(buf, static_cast<size_t>(ptr - buf));
}

void PutVarint64(std::string* dst, uint64_t value) {
  char buf[10];
  char* ptr = EncodeVarint64(buf, value);
  dst->append(buf, static_cast<size_t>(ptr - buf));
}

void PutLengthPrefixedSlice(std::string* dst, const Slice& value) {
  PutVarint32(dst, static_cast<uint32_t>(value.size()));
  dst->append(value.data(), value.size());
}

const char* GetVarint32Ptr(const char* p, const char* limit, uint32_t* value) noexcept {
  uint32_t result = 0;
  for (uint32_t shift = 0; shift <= 28 && p < limit; shift += 7) {
    uint32_t byte = static_cast<uint8_t>(*p);
    if (shift == 28 && byte > 15) return nullptr;
    ++p;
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

const char* GetVarint64Ptr(const char* p, const char* limit, uint64_t* value) noexcept {
  uint64_t result = 0;
  for (uint32_t shift = 0; shift <= 63 && p < limit; shift += 7) {
    uint64_t byte = static_cast<uint8_t>(*p);
    if (shift == 63 && byte > 1) return nullptr;
    ++p;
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

bool GetVarint32(Slice* input, uint32_t* value) noexcept {
  const char* p = input->data();
  const char* limit = p + input->size();
  const char* q = GetVarint32Ptr(p, limit, value);
  if (q == nullptr) return false;
  *input = Slice(q, static_cast<size_t>(limit - q));
  return true;
}

bool GetVarint64(Slice* input, uint64_t* value) noexcept {
  const char* p = input->data();
  const char* limit = p + input->size();
  const char* q = GetVarint64Ptr(p, limit, value);
  if (q == nullptr) return false;
  *input = Slice(q, static_cast<size_t>(limit - q));
  return true;
}

bool GetLengthPrefixedSlice(Slice* input, Slice* result) noexcept {
  uint32_t len = 0;
  if (!GetVarint32(input, &len) || input->size() < len) {
    return false;
  }
  *result = Slice(input->data(), len);
  input->remove_prefix(len);
  return true;
}

}  // namespace kestreldb::coding
