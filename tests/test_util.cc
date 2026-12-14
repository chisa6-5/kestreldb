#include "test_framework.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "util/arena.h"
#include "util/bloom.h"
#include "util/coding.h"
#include "util/compression.h"
#include "util/crc32c.h"
#include "util/lru_cache.h"

using namespace kestreldb;

TEST(Crc32cStandardVectorAndMask) {
  // Standard Castagnoli CRC32C check value for ASCII "123456789" is 0xE3069283.
  const char* digits = "123456789";
  uint32_t crc = crc32c::Value(digits, 9);
  ASSERT_EQ(crc, 0xE3069283U);

  // Incremental Extend must match one-shot Value.
  uint32_t part = crc32c::Value(digits, 4);
  part = crc32c::Extend(part, digits + 4, 5);
  ASSERT_EQ(part, crc);

  // Mask / Unmask round-trip.
  uint32_t masked = crc32c::Mask(crc);
  ASSERT_TRUE(masked != crc);
  ASSERT_EQ(crc32c::Unmask(masked), crc);
}

TEST(CodingFixedAndVarint) {
  std::string buf;
  coding::PutFixed32(&buf, 0x12345678U);
  coding::PutFixed64(&buf, 0x0123456789ABCDEFULL);
  ASSERT_EQ(coding::DecodeFixed32(buf.data()), 0x12345678U);
  ASSERT_EQ(coding::DecodeFixed64(buf.data() + 4), 0x0123456789ABCDEFULL);

  std::string vbuf;
  const std::vector<uint64_t> nums = {
      0, 1, 127, 128, 16383, 16384, 0xFFFFFFFFULL,
      std::numeric_limits<uint64_t>::max()};
  for (uint64_t v : nums) coding::PutVarint64(&vbuf, v);

  Slice in(vbuf);
  for (uint64_t expected : nums) {
    uint64_t got = 0;
    ASSERT_TRUE(coding::GetVarint64(&in, &got));
    ASSERT_EQ(got, expected);
  }
  ASSERT_TRUE(in.empty());

  std::string sbuf;
  coding::PutLengthPrefixedSlice(&sbuf, "hello");
  coding::PutLengthPrefixedSlice(&sbuf, "");
  coding::PutLengthPrefixedSlice(&sbuf, "kestreldb");
  Slice sin(sbuf);
  Slice out;
  ASSERT_TRUE(coding::GetLengthPrefixedSlice(&sin, &out));
  ASSERT_EQ(out.ToString(), "hello");
  ASSERT_TRUE(coding::GetLengthPrefixedSlice(&sin, &out));
  ASSERT_EQ(out.ToString(), "");
  ASSERT_TRUE(coding::GetLengthPrefixedSlice(&sin, &out));
  ASSERT_EQ(out.ToString(), "kestreldb");
  ASSERT_TRUE(sin.empty());
}

TEST(ArenaAllocationsAndAlignment) {
  Arena arena;
  size_t total = 0;
  for (size_t i = 1; i <= 500; ++i) {
    char* p = (i % 3 == 0) ? arena.AllocateAligned(i * 7) : arena.Allocate(i * 7);
    ASSERT_TRUE(p != nullptr);
    if (i % 3 == 0) {
      ASSERT_EQ(reinterpret_cast<uintptr_t>(p) % alignof(void*), 0U);
    }
    p[0] = static_cast<char>(i & 0xFF);
    total += i * 7;
  }
  ASSERT_TRUE(arena.MemoryUsage() >= total);
}

TEST(BloomFilterZeroFalseNegativesAndLowFpr) {
  BloomFilter bf(10);
  std::vector<std::string> keys;
  keys.reserve(10000);
  for (int i = 0; i < 10000; ++i) {
    keys.push_back("present_key_" + std::to_string(i));
  }

  std::string filter;
  bf.CreateFilter(keys, &filter);

  // Zero false negatives.
  for (const auto& k : keys) {
    ASSERT_TRUE(BloomFilter::KeyMayMatch(k, filter));
  }

  // False positive rate at 10 bits/key should be ~0.8% (strictly < 2%).
  int false_positives = 0;
  for (int i = 0; i < 10000; ++i) {
    std::string absent = "absent_key_" + std::to_string(i);
    if (BloomFilter::KeyMayMatch(absent, filter)) {
      ++false_positives;
    }
  }
  double fpr = static_cast<double>(false_positives) / 10000.0;
  ASSERT_TRUE(fpr < 0.02);
}

TEST(FastLZCompressionRoundTrip) {
  std::vector<std::string> payloads;
  payloads.push_back("");
  payloads.push_back("a");
  payloads.push_back(std::string(4096, 'Z'));

  std::string json_rep;
  for (int i = 0; i < 100; ++i) {
    json_rep += "{\"sensor\":\"node_" + std::to_string(i % 5) +
                "\",\"status\":\"healthy\",\"temp\":24.5}\n";
  }
  payloads.push_back(json_rep);

  // Incompressible pseudo-random payload
  std::mt19937 rng(777);
  std::string random_data(2048, '\0');
  for (char& c : random_data) c = static_cast<char>(rng() & 0xFF);
  payloads.push_back(random_data);

  for (size_t i = 0; i < payloads.size(); ++i) {
    std::string comp, decomp;
    ASSERT_TRUE(compression::CompressFastLZ(payloads[i], &comp));
    ASSERT_TRUE(compression::DecompressFastLZ(comp, &decomp));
    ASSERT_EQ(decomp, payloads[i]);
    if (i == 2 || i == 3) {
      // Highly repetitive payloads must compress dramatically.
      ASSERT_TRUE(comp.size() < payloads[i].size() / 4);
    }
  }

  // Corrupted compressed buffer must fail gracefully without crashing.
  std::string bad("\xFF\xFF\xFF\x01\x80\x05", 6);
  std::string out;
  ASSERT_TRUE(!compression::DecompressFastLZ(bad, &out));
}

TEST(ShardedLRUCacheEvictionAndConcurrency) {
  ShardedLRUCache cache(16 * 1024, 16);

  for (uint64_t i = 0; i < 200; ++i) {
    auto buf = std::make_shared<std::string>(512, static_cast<char>('a' + (i % 26)));
    cache.Put(1, i * 512, buf);
  }
  ASSERT_TRUE(cache.Usage() <= 16 * 1024 + 4096);

  // Multi-threaded concurrent Put/Get/Evict stress test.
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&cache, t]() {
      for (uint64_t i = 0; i < 1000; ++i) {
        uint64_t fnum = static_cast<uint64_t>((t + i) % 4);
        uint64_t off = (i % 50) * 64;
        if (i % 3 == 0) {
          cache.Put(fnum, off, std::make_shared<std::string>(128, 'x'));
        } else {
          auto v = cache.Get(fnum, off);
          (void)v;
        }
      }
    });
  }
  for (auto& th : threads) th.join();

  cache.EvictFile(0);
  ASSERT_TRUE(cache.Hits() + cache.Misses() > 0);
}

int main() { return kestreldb::test::RunAllTests("UtilTest"); }
