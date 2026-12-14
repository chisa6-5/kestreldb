#include "test_framework.h"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "kestreldb/db.h"

using namespace kestreldb;

namespace {

std::string TempDBPath(const std::string& name) {
  auto root = std::filesystem::current_path() / ".kestreldb_tmp";
  std::error_code ec;
  std::filesystem::create_directories(root, ec);
  auto p = root / ("kestreldb_test_" + name);
  DB::DestroyDB(p.string());
  return p.string();
}

}  // namespace

TEST(BasicCrudAndWriteBatch) {
  const std::string dir = TempDBPath("basic");
  Options opts;
  std::unique_ptr<DB> db;
  ASSERT_OK(DB::Open(opts, dir, &db));

  ASSERT_OK(db->Put(WriteOptions{}, "k1", "v1"));
  ASSERT_OK(db->Put(WriteOptions{}, "k2", ""));
  ASSERT_OK(db->Put(WriteOptions{}, "big", std::string(65536, 'Q')));

  std::string val;
  ASSERT_OK(db->Get(ReadOptions{}, "k1", &val));
  ASSERT_EQ(val, "v1");
  ASSERT_OK(db->Get(ReadOptions{}, "k2", &val));
  ASSERT_EQ(val, "");
  ASSERT_OK(db->Get(ReadOptions{}, "big", &val));
  ASSERT_EQ(val.size(), 65536U);
  ASSERT_TRUE(db->Get(ReadOptions{}, "missing", &val).IsNotFound());

  // Atomic WriteBatch
  WriteBatch batch;
  batch.Put("k1", "v1_updated");
  batch.Delete("k2");
  batch.Put("k3", "v3");
  ASSERT_OK(db->Write(WriteOptions{}, batch));

  ASSERT_OK(db->Get(ReadOptions{}, "k1", &val));
  ASSERT_EQ(val, "v1_updated");
  ASSERT_TRUE(db->Get(ReadOptions{}, "k2", &val).IsNotFound());
  ASSERT_OK(db->Get(ReadOptions{}, "k3", &val));
  ASSERT_EQ(val, "v3");

  db.reset();
  DB::DestroyDB(dir);
}

TEST(MvccSnapshotsSurviveFlushAndCompaction) {
  const std::string dir = TempDBPath("mvcc");
  Options opts;
  opts.write_buffer_size = 16 * 1024;
  std::unique_ptr<DB> db;
  ASSERT_OK(DB::Open(opts, dir, &db));

  ASSERT_OK(db->Put(WriteOptions{}, "account:1", "100"));
  const Snapshot* s1 = db->GetSnapshot();

  ASSERT_OK(db->Put(WriteOptions{}, "account:1", "250"));
  const Snapshot* s2 = db->GetSnapshot();

  ASSERT_OK(db->Delete(WriteOptions{}, "account:1"));
  const Snapshot* s3 = db->GetSnapshot();

  ASSERT_OK(db->Put(WriteOptions{}, "account:1", "999"));

  // Force flush and full compaction while snapshots are pinned!
  ASSERT_OK(db->Flush());
  ASSERT_OK(db->CompactAll());

  std::string val;
  ReadOptions ro;

  ro.snapshot = s1;
  ASSERT_OK(db->Get(ro, "account:1", &val));
  ASSERT_EQ(val, "100");

  ro.snapshot = s2;
  ASSERT_OK(db->Get(ro, "account:1", &val));
  ASSERT_EQ(val, "250");

  ro.snapshot = s3;
  ASSERT_TRUE(db->Get(ro, "account:1", &val).IsNotFound());

  // Latest view
  ASSERT_OK(db->Get(ReadOptions{}, "account:1", &val));
  ASSERT_EQ(val, "999");

  // Iterator with snapshot s1 must also see historical state.
  ro.snapshot = s1;
  auto it = db->NewIterator(ro);
  it->SeekToFirst();
  ASSERT_TRUE(it->Valid());
  ASSERT_EQ(it->key().ToString(), "account:1");
  ASSERT_EQ(it->value().ToString(), "100");
  it->Next();
  ASSERT_TRUE(!it->Valid());

  db->ReleaseSnapshot(s1);
  db->ReleaseSnapshot(s2);
  db->ReleaseSnapshot(s3);
  ASSERT_OK(db->CompactAll());

  ASSERT_OK(db->Get(ReadOptions{}, "account:1", &val));
  ASSERT_EQ(val, "999");

  db.reset();
  DB::DestroyDB(dir);
}

TEST(CrashRecoveryFromWalAndManifest) {
  const std::string dir = TempDBPath("recovery");
  Options opts;
  opts.write_buffer_size = 4 * 1024 * 1024;  // Keep phase 2 writes WAL-only!

  {
    std::unique_ptr<DB> db;
    ASSERT_OK(DB::Open(opts, dir, &db));
    for (int i = 0; i < 200; ++i) {
      ASSERT_OK(db->Put(WriteOptions{}, "flushed_" + std::to_string(i),
                        "val_" + std::to_string(i)));
    }
    ASSERT_OK(db->Flush());

    // Unflushed WAL-only mutations (puts, overwrites, deletes).
    WriteOptions sync_wo;
    sync_wo.sync = true;
    for (int i = 0; i < 100; ++i) {
      ASSERT_OK(db->Put(sync_wo, "wal_" + std::to_string(i),
                        "recovered_" + std::to_string(i)));
    }
    ASSERT_OK(db->Delete(sync_wo, "flushed_42"));
    ASSERT_OK(db->Put(sync_wo, "flushed_99", "overwritten_in_wal"));
  }

  // Append torn garbage bytes to the active WAL to simulate sudden power loss.
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().extension() == ".wal") {
      std::ofstream ofs(entry.path(), std::ios::binary | std::ios::app);
      ofs.write("\x11\x22\x33\x44\x99\x00\x01" "corrupt_tail", 19);
    }
  }

  // Reopen and verify full recovery.
  {
    std::unique_ptr<DB> db;
    ASSERT_OK(DB::Open(opts, dir, &db));
    std::string val;
    for (int i = 0; i < 200; ++i) {
      std::string k = "flushed_" + std::to_string(i);
      Status s = db->Get(ReadOptions{}, k, &val);
      if (i == 42) {
        ASSERT_TRUE(s.IsNotFound());
      } else if (i == 99) {
        ASSERT_OK(s);
        ASSERT_EQ(val, "overwritten_in_wal");
      } else {
        ASSERT_OK(s);
        ASSERT_EQ(val, "val_" + std::to_string(i));
      }
    }
    for (int i = 0; i < 100; ++i) {
      ASSERT_OK(db->Get(ReadOptions{}, "wal_" + std::to_string(i), &val));
      ASSERT_EQ(val, "recovered_" + std::to_string(i));
    }
  }

  DB::DestroyDB(dir);
}

TEST(LeveledCompactionAndBidirectionalRangeScan) {
  const std::string dir = TempDBPath("compaction");
  Options opts;
  opts.write_buffer_size = 32 * 1024;
  opts.block_size = 1024;
  opts.max_file_size = 48 * 1024;
  opts.l0_compaction_trigger = 3;
  opts.l1_max_bytes = 96 * 1024;
  opts.bloom_bits_per_key = 10;
  opts.compression = CompressionType::kFastLZ;

  std::map<std::string, std::string> oracle;
  std::mt19937 rng(2026);

  {
    std::unique_ptr<DB> db;
    ASSERT_OK(DB::Open(opts, dir, &db));

    // Perform 5,000 mixed inserts, overwrites, and deletes across 1,500 keys.
    for (int step = 0; step < 5000; ++step) {
      int id = static_cast<int>(rng() % 1500);
      char kbuf[32];
      std::snprintf(kbuf, sizeof(kbuf), "item_%05d", id);
      std::string key(kbuf);
      if (step % 5 == 0) {
        ASSERT_OK(db->Delete(WriteOptions{}, key));
        oracle.erase(key);
      } else {
        std::string val =
            "v_" + std::to_string(step) + "_" +
            std::string(64, static_cast<char>('a' + (step % 26)));
        ASSERT_OK(db->Put(WriteOptions{}, key, val));
        oracle[key] = val;
      }
    }

    ASSERT_OK(db->Flush());
    ASSERT_OK(db->CompactAll());

    auto st = db->GetStats();
    ASSERT_TRUE(st.flushes_completed >= 4);
    ASSERT_TRUE(st.compactions_completed >= 1);

    // Verify forward full scan matches oracle exactly.
    auto it = db->NewIterator(ReadOptions{});
    auto oit = oracle.begin();
    for (it->SeekToFirst(); it->Valid(); it->Next(), ++oit) {
      ASSERT_TRUE(oit != oracle.end());
      ASSERT_EQ(it->key().ToString(), oit->first);
      ASSERT_EQ(it->value().ToString(), oit->second);
    }
    ASSERT_OK(it->status());
    ASSERT_TRUE(oit == oracle.end());

    // Verify reverse full scan matches oracle exactly.
    auto roit = oracle.rbegin();
    for (it->SeekToLast(); it->Valid(); it->Prev(), ++roit) {
      ASSERT_TRUE(roit != oracle.rend());
      ASSERT_EQ(it->key().ToString(), roit->first);
      ASSERT_EQ(it->value().ToString(), roit->second);
    }
    ASSERT_OK(it->status());
    ASSERT_TRUE(roit == oracle.rend());

    // Verify point lookup for every key (present and deleted).
    std::string val;
    for (int id = 0; id < 1500; ++id) {
      char kbuf[32];
      std::snprintf(kbuf, sizeof(kbuf), "item_%05d", id);
      Status s = db->Get(ReadOptions{}, kbuf, &val);
      auto found = oracle.find(kbuf);
      if (found == oracle.end()) {
        ASSERT_TRUE(s.IsNotFound());
      } else {
        ASSERT_OK(s);
        ASSERT_EQ(val, found->second);
      }
    }
  }

  // Reopen after compaction and verify persistence.
  {
    std::unique_ptr<DB> db;
    ASSERT_OK(DB::Open(opts, dir, &db));
    std::string val;
    for (const auto& [k, v] : oracle) {
      ASSERT_OK(db->Get(ReadOptions{}, k, &val));
      ASSERT_EQ(val, v);
    }
  }

  DB::DestroyDB(dir);
}

TEST(CompactLevelPreservesSnapshotsAndDoesNotFlush) {
  auto dir = TempDBPath("manual");
  Options options;
  options.enable_background_compaction = false;
  options.max_levels = 3;
  std::unique_ptr<DB> db;
  ASSERT_OK(DB::Open(options, dir, &db));
  ASSERT_TRUE(db->CompactLevel(-1).IsInvalidArgument());
  ASSERT_TRUE(db->CompactLevel(2).IsInvalidArgument());
  ASSERT_OK(db->Put({}, "key", "old"));
  auto snap = db->GetSnapshot();
  ASSERT_OK(db->Flush());
  ASSERT_OK(db->Put({}, "key", "new"));
  ASSERT_OK(db->Flush());
  ASSERT_OK(db->Put({}, "other", "buffered"));
  ASSERT_OK(db->CompactLevel(0));
  auto stats = db->GetStats();
  ASSERT_EQ(stats.levels[0].num_files, 0U);
  ASSERT_EQ(stats.levels[1].num_files, 1U);
  ASSERT_EQ(stats.compaction_entries_dropped, 0U);
  ASSERT_EQ(stats.memtable_entries, 1U);
  ASSERT_TRUE(stats.wal_bytes > 0);
  std::string value;
  ASSERT_OK(db->Get({.snapshot = snap}, "key", &value));
  ASSERT_EQ(value, "old");
  db->ReleaseSnapshot(snap);
  ASSERT_OK(db->CompactLevel(1));
  ASSERT_EQ(db->GetStats().compaction_entries_dropped, 1U);
  ASSERT_EQ(db->GetStats().levels[2].num_files, 1U);
  ASSERT_OK(db->Get({}, "key", &value));
  ASSERT_EQ(value, "new");
  db.reset();
  ASSERT_OK(DB::DestroyDB(dir));
}

TEST(ExplainObservesOnlyTheActualLookup) {
  auto dir = TempDBPath("trace");
  Options options;
  options.enable_background_compaction = false;
  std::unique_ptr<DB> db;
  ASSERT_OK(DB::Open(options, dir, &db));
  ReadTrace trace;
  ReadOptions read{.trace = &trace};
  std::string value;
  ASSERT_OK(db->Put({}, "b", "baseline"));
  ASSERT_OK(db->Get(read, "b", &value));
  ASSERT_EQ(trace.probes.size(), 1U);
  ASSERT_EQ(trace.probes[0].sequence, 1U);
  ASSERT_OK(db->CompactAll());
  auto snap = db->GetSnapshot();
  ASSERT_OK(db->Put({}, "a", "first"));
  ASSERT_OK(db->Put({}, "z", "last"));
  ASSERT_OK(db->Flush());
  auto files = db->GetLiveFiles();
  ASSERT_EQ(files.size(), 2U);
  ASSERT_EQ(files[0].smallest_key, "a");
  ASSERT_EQ(files[0].largest_key, "z");
  ASSERT_EQ(files[1].level, 1);
  auto before = db->GetStats();
  ASSERT_OK(db->Get(read, "b", &value));
  ASSERT_EQ(value, "baseline");
  ASSERT_EQ(trace.snapshot_sequence, 3U);
  ASSERT_EQ(trace.probes.size(), 3U);
  ASSERT_TRUE(trace.probes[0].result == ReadProbe::Result::kMiss);
  ASSERT_TRUE(trace.probes[1].result == ReadProbe::Result::kBloomReject);
  ASSERT_TRUE(trace.probes[1].block == ReadProbe::Block::kNone);
  ASSERT_EQ(trace.probes[1].file_number, files[0].file_number);
  ASSERT_TRUE(trace.probes[2].block == ReadProbe::Block::kFile);
  ASSERT_EQ(trace.probes[2].sequence, 1U);
  ASSERT_EQ(db->GetStats().total_reads, before.total_reads + 1);
  ASSERT_OK(db->Get(read, "b", &value));
  ASSERT_TRUE(trace.probes.back().block == ReadProbe::Block::kCache);

  ASSERT_OK(db->Delete({}, "b"));
  ASSERT_TRUE(db->Get(read, "b", &value).IsNotFound());
  ASSERT_EQ(trace.probes.size(), 1U);
  ASSERT_TRUE(trace.probes[0].result == ReadProbe::Result::kTombstone);
  ASSERT_EQ(trace.probes[0].sequence, 4U);
  ASSERT_OK(db->CompactAll());
  ASSERT_TRUE(db->Get(read, "b", &value).IsNotFound());
  ASSERT_TRUE(trace.probes.back().result == ReadProbe::Result::kTombstone);
  read.snapshot = snap;
  ASSERT_OK(db->Get(read, "b", &value));
  ASSERT_EQ(trace.snapshot_sequence, 1U);
  ASSERT_EQ(value, "baseline");
  ASSERT_EQ(db->GetStats().active_snapshots, 1U);
  db->ReleaseSnapshot(snap);
  db.reset();
  ASSERT_OK(DB::DestroyDB(dir));
}

TEST(MultiThreadedStressTest) {
  const std::string dir = TempDBPath("mt_stress");
  Options opts;
  opts.write_buffer_size = 64 * 1024;
  opts.l0_compaction_trigger = 3;
  opts.l1_max_bytes = 256 * 1024;

  std::unique_ptr<DB> db;
  ASSERT_OK(DB::Open(opts, dir, &db));

  std::atomic<bool> failed{false};
  std::atomic<bool> writers_done{false};

  // 4 writer threads writing disjoint key partitions.
  std::vector<std::thread> writers;
  for (int t = 0; t < 4; ++t) {
    writers.emplace_back([&, t]() {
      for (int i = 0; i < 600; ++i) {
        std::string k = "t" + std::to_string(t) + "_k_" + std::to_string(i);
        std::string v = "payload_" + std::to_string(t) + "_" + std::to_string(i);
        if (!db->Put(WriteOptions{}, k, v).ok()) {
          failed.store(true);
          return;
        }
      }
    });
  }

  // 4 concurrent reader + snapshot + iterator threads.
  std::vector<std::thread> readers;
  for (int r = 0; r < 4; ++r) {
    readers.emplace_back([&, r]() {
      std::mt19937 rng(100 + r);
      std::string val;
      while (!writers_done.load(std::memory_order_acquire)) {
        int t = static_cast<int>(rng() % 4);
        int i = static_cast<int>(rng() % 600);
        std::string k = "t" + std::to_string(t) + "_k_" + std::to_string(i);
        Status s = db->Get(ReadOptions{}, k, &val);
        if (s.ok()) {
          std::string expected =
              "payload_" + std::to_string(t) + "_" + std::to_string(i);
          if (val != expected) failed.store(true);
        } else if (!s.IsNotFound()) {
          failed.store(true);
        }

        if (i % 50 == 0) {
          auto it = db->NewIterator(ReadOptions{});
          it->Seek(k);
          int steps = 0;
          while (it->Valid() && steps < 5) {
            it->Next();
            ++steps;
          }
          if (!it->status().ok()) failed.store(true);
        }
      }
    });
  }

  for (auto& w : writers) w.join();
  writers_done.store(true, std::memory_order_release);
  for (auto& r : readers) r.join();

  ASSERT_TRUE(!failed.load());

  // Verify every single written key exists with exact value.
  std::string val;
  for (int t = 0; t < 4; ++t) {
    for (int i = 0; i < 600; ++i) {
      std::string k = "t" + std::to_string(t) + "_k_" + std::to_string(i);
      std::string expected =
          "payload_" + std::to_string(t) + "_" + std::to_string(i);
      ASSERT_OK(db->Get(ReadOptions{}, k, &val));
      ASSERT_EQ(val, expected);
    }
  }

  db.reset();
  DB::DestroyDB(dir);
}

int main() { return kestreldb::test::RunAllTests("DBTest"); }
