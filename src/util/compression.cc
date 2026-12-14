#include "util/compression.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

#include "util/coding.h"

namespace kestreldb::compression {

namespace {

constexpr size_t kHashBits = 12;
constexpr size_t kHashSize = 1U << kHashBits;
constexpr size_t kMinMatch = 4;
constexpr size_t kMaxMatch = 131;  // 4 + 127
constexpr size_t kMaxOffset = 65535;
constexpr size_t kMaxLiteral = 128;

inline uint32_t Hash4(const uint8_t* p) noexcept {
  uint32_t v = coding::DecodeFixed32(reinterpret_cast<const char*>(p));
  return (v * 2654435761U) >> (32 - kHashBits);
}

void EmitLiterals(const uint8_t* src, size_t len, std::string* out) {
  while (len > 0) {
    const size_t chunk = std::min(len, kMaxLiteral);
    out->push_back(static_cast<char>(chunk - 1));  // High bit 0
    out->append(reinterpret_cast<const char*>(src), chunk);
    src += chunk;
    len -= chunk;
  }
}

}  // namespace

bool CompressFastLZ(const Slice& input, std::string* output) {
  output->clear();
  coding::PutVarint32(output, static_cast<uint32_t>(input.size()));
  if (input.empty()) return true;

  const auto* src = reinterpret_cast<const uint8_t*>(input.data());
  const size_t n = input.size();
  output->reserve(n / 2 + 16);

  std::array<uint32_t, kHashSize> hash_table;
  hash_table.fill(0xFFFFFFFFU);

  size_t ip = 0;
  size_t anchor = 0;

  while (ip + kMinMatch <= n) {
    const uint32_t h = Hash4(src + ip);
    const uint32_t candidate = hash_table[h];
    hash_table[h] = static_cast<uint32_t>(ip);

    if (candidate != 0xFFFFFFFFU && ip > candidate &&
        (ip - candidate) <= kMaxOffset &&
        std::memcmp(src + candidate, src + ip, kMinMatch) == 0) {
      // Flush pending literals before emitting the match.
      if (ip > anchor) {
        EmitLiterals(src + anchor, ip - anchor, output);
      }

      size_t match_len = kMinMatch;
      const size_t max_len = std::min(kMaxMatch, n - ip);
      while (match_len < max_len && src[candidate + match_len] == src[ip + match_len]) {
        ++match_len;
      }

      const uint16_t offset = static_cast<uint16_t>(ip - candidate);
      const uint8_t tag = static_cast<uint8_t>(0x80U | (match_len - kMinMatch));
      output->push_back(static_cast<char>(tag));
      output->push_back(static_cast<char>(offset & 0xFFU));
      output->push_back(static_cast<char>((offset >> 8) & 0xFFU));

      ip += match_len;
      anchor = ip;
      continue;
    }
    ++ip;
  }

  if (anchor < n) {
    EmitLiterals(src + anchor, n - anchor, output);
  }
  return true;
}

bool DecompressFastLZ(const Slice& input, std::string* output) {
  output->clear();
  Slice in = input;
  uint32_t expected_len = 0;
  if (!coding::GetVarint32(&in, &expected_len)) {
    return false;
  }
  if (expected_len > 256U * 1024U * 1024U) {
    return false;
  }
  output->reserve(expected_len);

  const auto* p = reinterpret_cast<const uint8_t*>(in.data());
  const auto* end = p + in.size();

  while (p < end) {
    const uint8_t tag = *p++;
    if ((tag & 0x80U) == 0) {
      const size_t lit_len = static_cast<size_t>(tag & 0x7FU) + 1;
      if (static_cast<size_t>(end - p) < lit_len ||
          output->size() + lit_len > expected_len) {
        return false;
      }
      output->append(reinterpret_cast<const char*>(p), lit_len);
      p += lit_len;
    } else {
      if (end - p < 2) return false;
      const size_t match_len = static_cast<size_t>(tag & 0x7FU) + kMinMatch;
      const size_t offset = static_cast<size_t>(p[0]) | (static_cast<size_t>(p[1]) << 8);
      p += 2;
      if (offset == 0 || offset > output->size() ||
          output->size() + match_len > expected_len) {
        return false;
      }
      // Byte-by-byte copy handles overlapping RLE-style matches (offset < match_len).
      size_t start = output->size() - offset;
      for (size_t i = 0; i < match_len; ++i) {
        output->push_back((*output)[start + i]);
      }
    }
  }

  return output->size() == expected_len;
}

}  // namespace kestreldb::compression
