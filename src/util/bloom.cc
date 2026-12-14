#include "util/bloom.h"

#include <algorithm>
#include <cmath>

#include "util/coding.h"

namespace kestreldb {

BloomFilter::BloomFilter(int bits_per_key) : bits_per_key_(bits_per_key) {
  // Optimal probe count k = ln(2) * bits_per_key, clamped to [1, 30].
  int k = static_cast<int>(bits_per_key * 0.693147);
  if (k < 1) k = 1;
  if (k > 30) k = 30;
  k_ = static_cast<uint8_t>(k);
}

uint32_t BloomFilter::Hash(const char* data, size_t n, uint32_t seed) noexcept {
  constexpr uint32_t m = 0xc6a4a793U;
  constexpr uint32_t r = 24;
  const char* limit = data + n;
  uint32_t h = seed ^ (static_cast<uint32_t>(n) * m);

  while (data + 4 <= limit) {
    uint32_t w = coding::DecodeFixed32(data);
    data += 4;
    h += w;
    h *= m;
    h ^= (h >> 16);
  }

  switch (limit - data) {
    case 3:
      h += static_cast<uint32_t>(static_cast<uint8_t>(data[2])) << 16;
      [[fallthrough]];
    case 2:
      h += static_cast<uint32_t>(static_cast<uint8_t>(data[1])) << 8;
      [[fallthrough]];
    case 1:
      h += static_cast<uint32_t>(static_cast<uint8_t>(data[0]));
      h *= m;
      h ^= (h >> r);
      break;
    default:
      break;
  }
  return h;
}

template <typename KeyVec>
static void CreateFilterImpl(const KeyVec& keys, int bits_per_key, uint8_t k,
                             std::string* dst) {
  size_t bits = keys.size() * static_cast<size_t>(bits_per_key);
  if (bits < 64) bits = 64;

  const size_t bytes = (bits + 7) / 8;
  bits = bytes * 8;

  const size_t init_size = dst->size();
  dst->resize(init_size + bytes, 0);
  dst->push_back(static_cast<char>(k));  // Trailing byte stores k_

  char* array = &(*dst)[init_size];
  for (const auto& raw_key : keys) {
    Slice key(raw_key);
    uint32_t h = BloomFilter::Hash(key.data(), key.size(), 0xbc9f1d34U);
    const uint32_t delta = (h >> 17) | (h << 15);
    for (uint8_t j = 0; j < k; ++j) {
      const uint32_t bitpos = h % static_cast<uint32_t>(bits);
      array[bitpos / 8] |= static_cast<char>(1U << (bitpos % 8));
      h += delta;
    }
  }
}

void BloomFilter::CreateFilter(const std::vector<Slice>& keys, std::string* dst) const {
  CreateFilterImpl(keys, bits_per_key_, k_, dst);
}

void BloomFilter::CreateFilter(const std::vector<std::string>& keys, std::string* dst) const {
  CreateFilterImpl(keys, bits_per_key_, k_, dst);
}

bool BloomFilter::KeyMayMatch(const Slice& key, const Slice& bloom_filter) noexcept {
  const size_t len = bloom_filter.size();
  if (len < 2) return false;

  const char* array = bloom_filter.data();
  const size_t bits = (len - 1) * 8;
  const uint8_t k = static_cast<uint8_t>(array[len - 1]);
  if (k > 30) {
    // Reserved for potential future encodings; conservatively report match.
    return true;
  }

  uint32_t h = Hash(key.data(), key.size(), 0xbc9f1d34U);
  const uint32_t delta = (h >> 17) | (h << 15);
  for (uint8_t j = 0; j < k; ++j) {
    const uint32_t bitpos = h % static_cast<uint32_t>(bits);
    if ((static_cast<uint8_t>(array[bitpos / 8]) & (1U << (bitpos % 8))) == 0) {
      return false;
    }
    h += delta;
  }
  return true;
}

}  // namespace kestreldb
