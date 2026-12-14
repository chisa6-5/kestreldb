#include "test_framework.h"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "db/internal_key.h"
#include "table/block.h"
#include "table/block_builder.h"
#include "table/table.h"
#include "table/table_builder.h"
#include "util/lru_cache.h"

using namespace kestreldb;

TEST(BlockPrefixCompressionAndBidirectionalIter) {
  BlockBuilder builder(4);
  std::vector<std::pair<std::string, std::string>> expected;
  for (int i = 0; i < 100; ++i) {
    char kbuf[32];
    std::snprintf(kbuf, sizeof(kbuf), "user_profile_%05d", i);
    std::string ikey = MakeInternalKey(kbuf, 1000 + i, kTypeValue);
    std::string val = "payload_" + std::to_string(i);
    builder.Add(ikey, val);
    expected.emplace_back(ikey, val);
  }

  Slice finished = builder.Finish();
  auto buf = std::make_shared<const std::string>(finished.data(), finished.size());
  Block block(buf);
  ASSERT_TRUE(block.valid());

  auto it = block.NewIterator(true);
  it->SeekToFirst();
  for (size_t i = 0; i < expected.size(); ++i) {
    ASSERT_TRUE(it->Valid());
    ASSERT_EQ(it->key().ToString(), expected[i].first);
    ASSERT_EQ(it->value().ToString(), expected[i].second);
    it->Next();
  }
  ASSERT_TRUE(!it->Valid());

  // Reverse traversal
  it->SeekToLast();
  for (int i = static_cast<int>(expected.size()) - 1; i >= 0; --i) {
    ASSERT_TRUE(it->Valid());
    ASSERT_EQ(it->key().ToString(), expected[i].first);
    ASSERT_EQ(it->value().ToString(), expected[i].second);
    it->Prev();
  }
  ASSERT_TRUE(!it->Valid());

  // Binary search Seek
  LookupKey lk("user_profile_00057", 5000);
  it->Seek(lk.internal_key());
  ASSERT_TRUE(it->Valid());
  ASSERT_EQ(ExtractUserKey(it->key()).ToString(), "user_profile_00057");
  ASSERT_EQ(it->value().ToString(), "payload_57");
}

TEST(SSTableWriteReadBloomAndCorruptionDetection) {
  auto tmp_dir = std::filesystem::current_path() / ".kestreldb_tmp";
  std::error_code ec;
  std::filesystem::create_directories(tmp_dir, ec);
  const std::string sst_path = (tmp_dir / "kestreldb_test_table.sst").string();
  std::filesystem::remove(sst_path, ec);

  Options opts;
  opts.block_size = 512;
  opts.bloom_bits_per_key = 10;
  opts.compression = CompressionType::kFastLZ;

  const int N = 2000;
  {
    TableBuilder builder(opts, sst_path);
    ASSERT_OK(builder.status());
    for (int i = 0; i < N; ++i) {
      char kbuf[32];
      std::snprintf(kbuf, sizeof(kbuf), "key_%06d", i);
      std::string ikey = MakeInternalKey(kbuf, 5000 + i, kTypeValue);
      std::string val = "compressible_value_block_" + std::to_string(i % 10) + "_" +
                        std::string(40, 'x');
      builder.Add(ikey, val);
    }
    ASSERT_OK(builder.Finish());
    ASSERT_EQ(builder.NumEntries(), static_cast<uint64_t>(N));
  }

  auto cache = std::make_shared<ShardedLRUCache>(1024 * 1024, 4);
  std::shared_ptr<Table> table;
  ASSERT_OK(Table::Open(opts, 42, sst_path, cache, &table));

  // Verify every inserted key.
  ReadOptions ro;
  std::atomic<uint64_t> bloom_rejects{0};
  for (int i = 0; i < N; ++i) {
    char kbuf[32];
    std::snprintf(kbuf, sizeof(kbuf), "key_%06d", i);
    LookupKey lk(kbuf, 10000);
    std::string val;
    bool found = false, deleted = false;
    ASSERT_OK(table->InternalGet(ro, lk.internal_key(), &val, &found, &deleted,
                                 &bloom_rejects));
    ASSERT_TRUE(found && !deleted);
    std::string expected = "compressible_value_block_" + std::to_string(i % 10) +
                           "_" + std::string(40, 'x');
    ASSERT_EQ(val, expected);
  }

  // Verify Bloom filter rejects >97% of in-range missing keys.
  bloom_rejects.store(0);
  for (int i = 0; i < 1000; ++i) {
    char kbuf[32];
    std::snprintf(kbuf, sizeof(kbuf), "key_%06d_miss", i);
    LookupKey lk(kbuf, 10000);
    std::string val;
    bool found = false, deleted = false;
    ASSERT_OK(table->InternalGet(ro, lk.internal_key(), &val, &found, &deleted,
                                 &bloom_rejects));
    ASSERT_TRUE(!found);
  }
  ASSERT_TRUE(bloom_rejects.load() > 970);

  // Verify TwoLevelIterator forward & reverse scan counts.
  auto it = table->NewIterator(ro);
  int fwd_count = 0;
  for (it->SeekToFirst(); it->Valid(); it->Next()) ++fwd_count;
  ASSERT_OK(it->status());
  ASSERT_EQ(fwd_count, N);

  int rev_count = 0;
  for (it->SeekToLast(); it->Valid(); it->Prev()) ++rev_count;
  ASSERT_OK(it->status());
  ASSERT_EQ(rev_count, N);

  // Close table, corrupt a byte in data block 0, reopen with no cache -> must detect CRC error!
  table.reset();
  cache->Clear();
  {
    std::fstream fs(sst_path, std::ios::in | std::ios::out | std::ios::binary);
    ASSERT_TRUE(fs.is_open());
    fs.seekg(16);
    char b = 0;
    fs.read(&b, 1);
    b ^= 0x5A;
    fs.seekp(16);
    fs.write(&b, 1);
  }

  ASSERT_OK(Table::Open(opts, 43, sst_path, nullptr, &table));
  LookupKey lk("key_000000", 10000);
  std::string val;
  bool found = false, deleted = false;
  Status corrupt_s = table->InternalGet(ro, lk.internal_key(), &val, &found, &deleted);
  ASSERT_TRUE(corrupt_s.IsCorruption());

  table.reset();
  std::filesystem::remove(sst_path, ec);
}

int main() { return kestreldb::test::RunAllTests("TableTest"); }
