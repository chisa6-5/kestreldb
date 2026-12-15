#include "test_framework.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "kestreldb/db.h"

using namespace kestreldb;
namespace fs = std::filesystem;

namespace {

struct Fixture {
  std::string dir = ".kestreldb_tmp/recovery";
  Options options;
  std::unique_ptr<DB> db;

  Fixture() {
    options.enable_background_compaction = false;
    ASSERT_OK(DB::DestroyDB(dir));
    ASSERT_OK(Open());
  }
  ~Fixture() {
    db.reset();
    DB::DestroyDB(dir);
  }
  Status Open() { return DB::Open(options, dir, &db); }

  fs::path File(const std::string& extension) const {
    for (const auto& entry : fs::directory_iterator(dir)) {
      if (entry.path().extension() == extension) return entry.path();
    }
    throw std::runtime_error("Missing " + extension);
  }

  fs::path Manifest() const {
    std::ifstream current(fs::path(dir) / "CURRENT");
    std::string name;
    std::getline(current, name);
    return fs::path(dir) / name;
  }
};

void FlipByte(const fs::path& path, std::streamoff offset) {
  std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
  f.seekg(offset);
  char byte;
  ASSERT_TRUE(f.get(byte));
  f.seekp(offset);
  ASSERT_TRUE(f.put(byte ^ 0x40));
}

TEST(UnicodeDirectorySupportsFlushAndRecovery) {
  const auto path = fs::path(".kestreldb_tmp") / u8"\u6570\u636e \u5e93-\u03b1";
  const auto bytes = path.u8string();
  const std::string dir(bytes.begin(), bytes.end());
  ASSERT_OK(DB::DestroyDB(dir));
  std::unique_ptr<DB> db;
  ASSERT_OK(DB::Open({}, dir, &db));
  ASSERT_OK(db->Put({}, "base", "from table"));
  ASSERT_OK(db->CompactAll());
  ASSERT_OK(db->Put({.sync = true}, "new", "from log"));
  db.reset();
  ASSERT_TRUE(fs::exists(path / "CURRENT"));
  ASSERT_OK(DB::Open({.create_if_missing = false}, dir, &db));
  std::string value;
  ASSERT_OK(db->Get({}, "base", &value));
  ASSERT_EQ(value, "from table");
  ASSERT_OK(db->Get({}, "new", &value));
  ASSERT_EQ(value, "from log");
  db.reset();
  ASSERT_OK(DB::DestroyDB(dir));
  ASSERT_TRUE(!fs::exists(path));
}

TEST(CorruptWalMustNotEraseLaterWrites) {
  Fixture f;
  ASSERT_OK(f.db->Put({}, "a", "one"));
  ASSERT_OK(f.db->Put({}, "b", "two"));
  f.db.reset();
  auto log = f.File(".wal");
  FlipByte(log, 9);
  ASSERT_TRUE(f.Open().IsCorruption());
  ASSERT_TRUE(!f.db);
  // Repair the byte. A failed open must leave the original WAL recoverable.
  FlipByte(log, 9);
  ASSERT_OK(f.Open());
  std::string value;
  ASSERT_OK(f.db->Get({}, "b", &value));
  ASSERT_EQ(value, "two");
}

TEST(CorruptManifestCannotBecomeEmptyDatabase) {
  Fixture f;
  ASSERT_OK(f.db->Put({}, "a", "one"));
  ASSERT_OK(f.db->Flush());
  f.db.reset();
  auto manifest = f.Manifest();
  FlipByte(manifest, 1);
  ASSERT_TRUE(f.Open().IsCorruption());
  ASSERT_EQ(f.Manifest(), manifest);
  FlipByte(manifest, 1);
  ASSERT_OK(f.Open());
  std::string value;
  ASSERT_OK(f.db->Get({}, "a", &value));
  ASSERT_EQ(value, "one");
  f.db.reset();
  fs::resize_file(f.Manifest(), 0);
  ASSERT_TRUE(f.Open().IsCorruption());
}

TEST(MissingWalIsNotAnEmptyLog) {
  Fixture f;
  ASSERT_OK(f.db->Put({}, "a", "value"));
  f.db.reset();
  auto wal = f.File(".wal");
  auto backup = wal.string() + ".bak";
  fs::rename(wal, backup);
  ASSERT_TRUE(f.Open().IsCorruption());
  fs::rename(backup, wal);
  ASSERT_OK(f.Open());
  std::string value;
  ASSERT_OK(f.db->Get({}, "a", &value));
  ASSERT_EQ(value, "value");
}

TEST(TornFragmentedBatchIsAllOrNothing) {
  Fixture f;
  ASSERT_OK(f.db->Put({}, "keep", "before"));
  WriteBatch batch;
  batch.Delete("keep");
  batch.Put("blob", std::string(90000, 'b'));
  batch.Put("last", "after");
  ASSERT_OK(f.db->Write({.sync = true}, batch));
  f.db.reset();
  auto log = f.File(".wal");
  auto length = fs::file_size(log);
  ASSERT_TRUE(length > 65536);
  fs::resize_file(log, length - 1);
  ASSERT_OK(f.Open());
  std::string value;
  ASSERT_OK(f.db->Get({}, "keep", &value));
  ASSERT_EQ(value, "before");
  ASSERT_TRUE(f.db->Get({}, "blob", &value).IsNotFound());
  ASSERT_TRUE(f.db->Get({}, "last", &value).IsNotFound());
  ASSERT_EQ(f.db->GetStats().latest_sequence, 1U);
}

TEST(CorruptLowerLevelFailsScanAndCompaction) {
  Fixture f;
  ASSERT_OK(f.db->Put({}, "a", "one"));
  ASSERT_OK(f.db->CompactAll());
  ASSERT_EQ(f.db->GetStats().levels[1].num_files, 1U);
  f.db.reset();
  auto file = f.File(".sst");
  FlipByte(file, 3);
  ASSERT_OK(f.Open());
  {
    auto it = f.db->NewIterator({});
    it->SeekToFirst();
    ASSERT_TRUE(it->status().IsCorruption());
    auto reverse = f.db->NewIterator({});
    reverse->SeekToLast();
    ASSERT_TRUE(reverse->status().IsCorruption());
  }
  ASSERT_OK(f.db->Put({}, "a", "two"));
  ASSERT_TRUE(f.db->CompactAll().IsCorruption());
  ASSERT_TRUE(fs::exists(file));
}

TEST(CannotDiscardLevelsOnReopen) {
  Fixture f;
  f.options.max_file_size = 128;
  f.options.block_size = 128;
  f.options.max_levels = 3;
  f.db.reset();
  ASSERT_OK(f.Open());
  for (unsigned i = 0; i < 150; ++i) {
    ASSERT_OK(f.db->Put({}, std::to_string(i), std::string(40, 'x')));
  }
  ASSERT_OK(f.db->CompactAll());
  ASSERT_TRUE(f.db->GetStats().levels[2].num_files > 0);
  f.db.reset();
  f.options.max_levels = 2;
  ASSERT_TRUE(f.Open().IsInvalidArgument());
  f.options.max_levels = 3;
  ASSERT_OK(f.Open());
  std::string value;
  ASSERT_OK(f.db->Get({}, "52", &value));
}

TEST(RejectSecondHandleAndInvalidOptions) {
  Fixture f;
  std::unique_ptr<DB> other;
  ASSERT_TRUE(DB::Open({}, f.dir, &other).IsIOError());
  f.db.reset();
  f.options.max_levels = 1;
  ASSERT_TRUE(f.Open().IsInvalidArgument());
  f.options.max_levels = 3;
  f.options.l0_compaction_trigger = 0;
  ASSERT_TRUE(f.Open().IsInvalidArgument());
  f.options.l0_compaction_trigger = 3;
  f.options.block_restart_interval = 0;
  ASSERT_TRUE(f.Open().IsInvalidArgument());
}

TEST(SmallWriteBufferStillMakesProgress) {
  Fixture f;
  f.db.reset();
  // A fresh skip list already owns an arena block larger than this limit.
  f.options.write_buffer_size = 128;
  ASSERT_OK(f.Open());
  ASSERT_OK(f.db->Put({}, "first", "one"));
  ASSERT_OK(f.db->Put({}, "second", "two"));
  ASSERT_OK(f.db->Flush());
  ASSERT_EQ(f.db->GetStats().flushes_completed, 2U);
}

TEST(ConcurrentForegroundFlushesInstallEachBatchOnce) {
  Fixture f;
  ASSERT_OK(f.db->Put({}, "first", std::string(80000, 'z')));
  std::vector<std::thread> threads;
  std::vector<Status> results(6);
  for (size_t i = 0; i < results.size(); ++i) {
    threads.emplace_back([&, i] { results[i] = f.db->Flush(); });
  }
  for (auto& t : threads) t.join();
  for (auto& s : results) ASSERT_OK(s);
  ASSERT_EQ(f.db->GetStats().flushes_completed, 1U);
  ASSERT_EQ(f.db->GetStats().levels[0].num_files, 1U);
}

const std::string kCrashDir = ".kestreldb_tmp/process_exit";

void WriteAndExit() {
  ASSERT_OK(DB::DestroyDB(kCrashDir));
  std::unique_ptr<DB> db;
  ASSERT_OK(DB::Open({}, kCrashDir, &db));
  ASSERT_OK(db->Put({}, "key", "base"));
  ASSERT_OK(db->Flush());
  WriteBatch batch;
  batch.Delete("key");
  batch.Put("blob", std::string(98000, 'x'));
  ASSERT_OK(db->Write({.sync = true}, batch));
  // Bypass DB::~DB, FILE destructors and the normal shutdown protocol.
  std::_Exit(0);
}

void CheckAfterExit() {
  std::unique_ptr<DB> db;
  Options options;
  options.create_if_missing = false;
  ASSERT_OK(DB::Open(options, kCrashDir, &db));
  std::string value;
  ASSERT_TRUE(db->Get({}, "key", &value).IsNotFound());
  ASSERT_OK(db->Get({}, "blob", &value));
  ASSERT_TRUE(value == std::string(98000, 'x'));
  ASSERT_EQ(db->GetStats().latest_sequence, 3U);
  db.reset();
  ASSERT_OK(DB::DestroyDB(kCrashDir));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 1) return kestreldb::test::RunAllTests("RecoveryTest");
  if (std::string(argv[1]) == "--write-and-exit") WriteAndExit();
  if (std::string(argv[1]) != "--check-after-exit") return 2;
  CheckAfterExit();
  return 0;
}
