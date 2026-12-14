#pragma once

#include <cstddef>
#include <cstdint>

namespace kestreldb::crc32c {

// Extend an existing CRC32C (Castagnoli) checksum with [data, data + n).
uint32_t Extend(uint32_t init_crc, const char* data, size_t n) noexcept;

// Compute CRC32C of [data, data + n).
inline uint32_t Value(const char* data, size_t n) noexcept {
  return Extend(0, data, n);
}

constexpr uint32_t kMaskDelta = 0xa282ead8U;

// Return a masked representation of crc so storing a CRC inside a CRC-protected
// payload cannot cancel out.
inline uint32_t Mask(uint32_t crc) noexcept {
  return ((crc >> 15) | (crc << 17)) + kMaskDelta;
}

inline uint32_t Unmask(uint32_t masked_crc) noexcept {
  uint32_t rot = masked_crc - kMaskDelta;
  return ((rot >> 17) | (rot << 15));
}

}  // namespace kestreldb::crc32c
