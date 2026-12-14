#include "test_framework.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "db/memtable.h"
#include "db/skiplist.h"
#include "db/wal.h"

using namespace kestreldb;

namespace {
struct Uint64Cmp {
  int operator()(uint64_t a, uint64_t b) const noexcept {
    if (a < b) return -1;
    if (a > b) return +1;
    return 0;
  }
};
}  // namespace

TEST(SkipListOrderingAndConcurrentLockFreeReads) {
  Arena arena;
  SkipList<uint64_t, Uint64Cmp> list(Uint64Cmp{}, &arena);

  std::atomic<bool> done{false};
  std::atomic<uint64_t> max_inserted{0};
  std::atomic<bool> reader_error{false};

  // Launch 4 lock-free concurrent readers while a single writer inserts 10,000 keys.
  std::vector<std::thread> readers;
  for (int r = 0; r < 4; ++r) {
    readers.emplace_back([&]() {
      while (!done.load(std::memory_order_acquire)) {
        uint64_t snapshot_max = max_inserted.load(std::memory_order_acquire);
        if (snapshot_max == 0) continue;
        // Every key <= snapshot_max must be visible (monotonic publication).
        uint64_t probe = (snapshot_max > 1) ? (snapshot_max / 2) : 1;
        if (!list.Contains(probe)) {
          reader_error.store(true);
        }
      }
    });
  }

  for (uint64_t i = 1; i <= 10000; ++i) {
    list.Insert(i);
    max_inserted.store(i, std::memory_order_release);
  }
  done.store(true, std::memory_order_release);
  for (auto& t : readers) t.join();

  ASSERT_TRUE(!reader_error.load());

  // Verify sorted order forward and backward.
  SkipList<uint64_t, Uint64Cmp>::Iterator it(&list);
  uint64_t expected = 1;
  for (it.SeekToFirst(); it.Valid(); it.Next(), ++expected) {
    ASSERT_EQ(it.key(), expected);
  }
  ASSERT_EQ(expected, 10001ULL);

  expected = 10000;
  for (it.SeekToLast(); it.Valid(); it.Prev(), --expected) {
    ASSERT_EQ(it.key(), expected);
  }
  ASSERT_EQ(expected, 0ULL);
}

TEST(MemTableMvccAndTombstones) {
  auto mem = std::make_shared<MemTable>();
  mem->Add(1, kTypeValue, "alpha", "v1");
  mem->Add(2, kTypeValue, "beta", "b1");
  mem->Add(3, kTypeValue, "alpha", "v2");
  mem->Add(4, kTypeDeletion, "alpha", "");
  mem->Add(5, kTypeValue, "alpha", "v3");

  std::string val;
  bool deleted = false;

  ASSERT_TRUE(mem->Get(LookupKey("alpha", 1), &val, &deleted));
  ASSERT_TRUE(!deleted && val == "v1");

  ASSERT_TRUE(mem->Get(LookupKey("alpha", 3), &val, &deleted));
  ASSERT_TRUE(!deleted && val == "v2");

  ASSERT_TRUE(mem->Get(LookupKey("alpha", 4), &val, &deleted));
  ASSERT_TRUE(deleted);

  ASSERT_TRUE(mem->Get(LookupKey("alpha", 5), &val, &deleted));
  ASSERT_TRUE(!deleted && val == "v3");

  ASSERT_TRUE(!mem->Get(LookupKey("gamma", 10), &val, &deleted));
}

TEST(WalFragmentationAndTornTailCrashRecovery) {
  auto tmp_dir = std::filesystem::current_path() / ".kestreldb_tmp";
  std::error_code ec;
  std::filesystem::create_directories(tmp_dir, ec);
  const std::string wal_path = (tmp_dir / "kestreldb_test_wal.wal").string();
  std::filesystem::remove(wal_path, ec);

  std::vector<std::string> records = {
      "short_rec_1",
      std::string(10000, 'A'),
      std::string(70000, 'B'),  // Spans 3 x 32KiB WAL blocks (First, Middle, Last)
      "final_good_record",
  };

  {
    wal::Writer w;
    ASSERT_OK(w.Open(wal_path));
    for (const auto& rec : records) {
      ASSERT_OK(w.AddRecord(rec));
    }
    ASSERT_OK(w.Sync());
  }

  // Simulate a torn power-loss write at the tail of the WAL.
  {
    std::ofstream ofs(wal_path, std::ios::binary | std::ios::app);
    ofs.write("\xDE\xAD\xBE\xEF\x50\x00\x01partial_crash_bytes", 26);
  }

  wal::Reader r;
  ASSERT_OK(r.Open(wal_path));
  std::vector<std::string> recovered;
  std::string rec;
  while (r.ReadRecord(&rec)) {
    recovered.push_back(rec);
  }
  ASSERT_OK(r.status());
  ASSERT_EQ(recovered.size(), records.size());
  for (size_t i = 0; i < records.size(); ++i) {
    ASSERT_EQ(recovered[i], records[i]);
  }

  std::filesystem::remove(wal_path, ec);
}

int main() { return kestreldb::test::RunAllTests("WalMemTableTest"); }
