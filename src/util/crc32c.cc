#include "util/crc32c.h"

#include <array>

namespace kestreldb::crc32c {

namespace {

constexpr uint32_t kCastagnoliPoly = 0x82F63B78U;

constexpr std::array<uint32_t, 256> BuildTable() noexcept {
  std::array<uint32_t, 256> table{};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t c = i;
    for (int k = 0; k < 8; ++k) {
      c = (c & 1U) ? (kCastagnoliPoly ^ (c >> 1)) : (c >> 1);
    }
    table[i] = c;
  }
  return table;
}

constexpr std::array<uint32_t, 256> kCrcTable = BuildTable();

}  // namespace

uint32_t Extend(uint32_t init_crc, const char* data, size_t n) noexcept {
  uint32_t crc = init_crc ^ 0xFFFFFFFFU;
  const auto* p = reinterpret_cast<const uint8_t*>(data);
  for (size_t i = 0; i < n; ++i) {
    crc = kCrcTable[(crc ^ p[i]) & 0xFFU] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFU;
}

}  // namespace kestreldb::crc32c
