#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "kestreldb/slice.h"

namespace kestreldb {

// Space-efficient Bloom Filter using Kirsch-Mitzenmacher double hashing.
class BloomFilter {
 public:
  explicit BloomFilter(int bits_per_key = 10);

  // Build a serialized filter from a list of user keys and append to *dst.
  void CreateFilter(const std::vector<Slice>& keys, std::string* dst) const;
  void CreateFilter(const std::vector<std::string>& keys, std::string* dst) const;

  // Return true if key MAY be in the set; false guarantees definite absence.
  static bool KeyMayMatch(const Slice& key, const Slice& bloom_filter) noexcept;

  static uint32_t Hash(const char* data, size_t n, uint32_t seed) noexcept;

 private:
  int bits_per_key_;
  uint8_t k_;  // Number of hash probes
};

}  // namespace kestreldb
