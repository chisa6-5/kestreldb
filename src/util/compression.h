#pragma once

#include <cstddef>
#include <string>

#include "kestreldb/slice.h"

namespace kestreldb::compression {

// FastLZ77: Zero-dependency hash-table LZ77 block compressor.
// Format: [varint32 uncompressed_len] followed by tagged tokens:
//   - Literal run: [0xxxxxxx] (len = (tag & 0x7F) + 1, 1..128 literal bytes)
//   - Backref match: [1LLLLLLL][offset_lo][offset_hi]
//       match_len = (tag & 0x7F) + 4 (4..131 bytes), offset in [1..65535].
bool CompressFastLZ(const Slice& input, std::string* output);

// Decompress a FastLZ77 block. Returns false if the payload is malformed.
bool DecompressFastLZ(const Slice& input, std::string* output);

}  // namespace kestreldb::compression
