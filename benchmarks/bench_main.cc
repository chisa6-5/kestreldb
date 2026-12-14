#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "kestreldb/db.h"

using namespace kestreldb;

namespace {

using Clock = std::chrono::steady_clock;

struct BenchResult {
  std::string name;
  size_t ops = 0;
  double elapsed_sec = 0.0;
  double mb_per_sec = 0.0;
  double p50_us = 0.0;
  double p95_us = 0.0;
  double p99_us = 0.0;
};

std::string MakeKey(uint64_t id) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "k_%014llu",
                static_cast<unsigned long long>(id));
  return std::string(buf);
}

std::string MakeValue(size_t size, uint64_t seed) {
  // Semi-compressible structured JSON-like payload mimicking real workloads.
  std::string out;
  out.reserve(size);
  std::string header = "{\"entity\":\"sensor_node\",\"region\":\"ap-east-1\",\"seq\":";
  out += header;
  out += std::to_string(seed);
  out += ",\"payload\":\"";
  static const char kAlpha[] = "abcdefghijklmnopqrstuvwxyz0123456789";
  uint64_t x = seed * 0x9e3779b97f4a7c15ULL + 1;
  while (out.size() + 2 < size) {
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    out.push_back(kAlpha[(x >> 32) % (sizeof(kAlpha) - 1)]);
  }
  out += "\"}";
  if (out.size() > size) out.resize(size);
  return out;
}

void ComputePercentiles(std::vector<double>& latencies_us, BenchResult* res) {
  if (latencies_us.empty()) return;
  std::sort(latencies_us.begin(), latencies_us.end());
  auto at = [&](double p) {
    size_t idx = static_cast<size_t>(p * static_cast<double>(latencies_us.size() - 1));
    return latencies_us[idx];
  };
  res->p50_us = at(0.50);
  res->p95_us = at(0.95);
  res->p99_us = at(0.99);
}

void PrintJson(const Options& options, size_t keys, const std::vector<BenchResult>& results,
               const DBStats& stats, uint64_t rejected, uint64_t block_requests) {
  // Benchmark names are fixed identifiers defined below.
  std::cout << std::setprecision(10)
            << "{\n  \"schema\": 1, \"keys\": " << keys
            << ", \"key_bytes\": 16, \"value_bytes\": 100, \"sync\": false,"
            << "\n  \"bloom_bits_per_key\": " << options.bloom_bits_per_key
            << ", \"cache_bytes\": " << options.block_cache_size
            << ", \"missing_bloom_rejects\": " << rejected
            << ", \"missing_cache_probes\": " << block_requests
            << ",\n  \"compactions\": " << stats.compactions_completed
            << ", \"compaction_io_bytes\": " << stats.bytes_compacted
            << ", \"workloads\": [\n";
  for (size_t i = 0; i < results.size(); ++i) {
    const auto& r = results[i];
    std::cout << "    {\"name\": \"" << r.name << "\", \"ops\": " << r.ops
              << ", \"seconds\": " << r.elapsed_sec
              << ", \"ops_per_sec\": " << (r.ops / r.elapsed_sec)
              << ", \"mib_per_sec\": " << r.mb_per_sec
              << ", \"p50_us\": " << r.p50_us << ", \"p95_us\": " << r.p95_us
              << ", \"p99_us\": " << r.p99_us << "}"
              << (i + 1 == results.size() ? "\n" : ",\n");
  }
  std::cout << "  ]\n}\n";
}

void PrintResults(const Options& opts, const std::vector<BenchResult>& results) {
  std::cout << "\n=======================================================================================\n";
  std::cout << "  KestrelDB (16 B keys, 100 B values, WAL sync=false, FastLZ, "
            << opts.bloom_bits_per_key << " bits/key, "
            << (opts.block_cache_size >> 20) << " MiB cache)\n";
  std::cout << "=======================================================================================\n";
  std::cout << std::left << std::setw(22) << "Benchmark" << std::right
            << std::setw(12) << "Ops/sec" << std::setw(12) << "MiB/sec"
            << std::setw(11) << "p50 (us)" << std::setw(11) << "p95 (us)"
            << std::setw(11) << "p99 (us)" << "\n";
  std::cout << "---------------------------------------------------------------------------------------\n";
  for (const auto& r : results) {
    const double ops_sec = static_cast<double>(r.ops) / r.elapsed_sec;
    std::cout << std::left << std::setw(22) << r.name << std::right
              << std::fixed << std::setprecision(0) << std::setw(12) << ops_sec
              << std::setprecision(2) << std::setw(12) << r.mb_per_sec
              << std::setprecision(2) << std::setw(11) << r.p50_us
              << std::setw(11) << r.p95_us << std::setw(11) << r.p99_us << "\n";
  }
  std::cout << "=======================================================================================\n";
}

}  // namespace

int main(int argc, char** argv) {
  size_t num_keys = 100000;
  bool have_count = false, json = false;
  Options opts;
  opts.block_cache_size = 32 * 1024 * 1024;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--json") json = true;
    else if (arg == "--no-bloom") opts.bloom_bits_per_key = 0;
    else if (arg == "--no-cache") opts.block_cache_size = 0;
    else {
      auto end = arg.data() + arg.size();
      auto parsed = std::from_chars(arg.data(), end, num_keys);
      if (have_count || parsed.ec != std::errc{} || parsed.ptr != end || num_keys < 100 ||
          num_keys > std::vector<double>().max_size()) {
        std::cerr << "Usage: kestreldb-bench [keys >= 100] [--json] [--no-bloom] [--no-cache]\n";
        return 2;
      }
      have_count = true;
    }
  }
  const size_t val_size = 100;
  const size_t entry_bytes = 16 + val_size;

  auto bench_root = std::filesystem::current_path() / ".kestreldb_tmp";
  std::error_code ec;
  std::filesystem::create_directories(bench_root, ec);
  const std::string db_dir = (bench_root / ("bench-" +
      std::to_string(Clock::now().time_since_epoch().count()))).string();
  if (ec || !std::filesystem::create_directory(db_dir, ec)) {
    std::cerr << "Could not create isolated benchmark directory\n";
    return 1;
  }
  struct Cleanup {
    std::string path;
    ~Cleanup() { DB::DestroyDB(path); }
  } cleanup{db_dir};

  std::unique_ptr<DB> db;
  Status s = DB::Open(opts, db_dir, &db);
  if (!s.ok()) {
    std::cerr << "Failed to open benchmark DB: " << s.ToString() << "\n";
    return 1;
  }

  std::vector<BenchResult> results;
  std::vector<std::string> values;
  values.reserve(1024);
  for (size_t i = 0; i < 1024; ++i) {
    values.push_back(MakeValue(val_size, i));
  }

  // 1. Sequential Write (fillseq)
  {
    BenchResult r;
    r.name = "fillseq";
    r.ops = num_keys;
    std::vector<double> lats;
    lats.reserve(num_keys);
    WriteOptions wo;
    auto t_start = Clock::now();
    for (size_t i = 0; i < num_keys; ++i) {
      auto op0 = Clock::now();
      s = db->Put(wo, MakeKey(i), values[i & 1023]);
      auto op1 = Clock::now();
      if (!s.ok()) {
        std::cerr << "fillseq error: " << s.ToString() << "\n";
        return 1;
      }
      lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
    }
    auto t_end = Clock::now();
    r.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
    r.mb_per_sec = (static_cast<double>(num_keys) * entry_bytes / (1024.0 * 1024.0)) / r.elapsed_sec;
    ComputePercentiles(lats, &r);
    results.push_back(r);
  }

  // 2. Random Write (fillrandom) — triggers flushes & background compactions
  {
    std::vector<uint64_t> perm(num_keys);
    for (size_t i = 0; i < num_keys; ++i) perm[i] = i;
    std::mt19937_64 rng(42);
    std::shuffle(perm.begin(), perm.end(), rng);

    BenchResult r;
    r.name = "fillrandom";
    r.ops = num_keys;
    std::vector<double> lats;
    lats.reserve(num_keys);
    WriteOptions wo;
    auto t_start = Clock::now();
    for (size_t i = 0; i < num_keys; ++i) {
      auto op0 = Clock::now();
      s = db->Put(wo, MakeKey(perm[i]), values[(i + 7) & 1023]);
      auto op1 = Clock::now();
      if (!s.ok()) return 1;
      lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
    }
    auto t_end = Clock::now();
    r.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
    r.mb_per_sec = (static_cast<double>(num_keys) * entry_bytes / (1024.0 * 1024.0)) / r.elapsed_sec;
    ComputePercentiles(lats, &r);
    results.push_back(r);
  }

  // Flush & compact so reads exercise real SSTables + Block Cache + Bloom Filters
  s = db->CompactAll();
  if (!s.ok()) {
    std::cerr << "Compaction failed: " << s.ToString() << "\n";
    return 1;
  }

  // 3. Random Point Read (readrandom — SSTable + Block Cache)
  {
    std::mt19937_64 rng(1337);
    std::uniform_int_distribution<uint64_t> dist(0, num_keys - 1);

    BenchResult r;
    r.name = "readrandom";
    r.ops = num_keys;
    std::vector<double> lats;
    lats.reserve(num_keys);
    ReadOptions ro;
    std::string val;
    auto t_start = Clock::now();
    for (size_t i = 0; i < num_keys; ++i) {
      uint64_t k = dist(rng);
      auto op0 = Clock::now();
      s = db->Get(ro, MakeKey(k), &val);
      auto op1 = Clock::now();
      if (!s.ok()) {
        std::cerr << "readrandom missing key: " << k << "\n";
        return 1;
      }
      lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
    }
    auto t_end = Clock::now();
    r.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
    r.mb_per_sec = (static_cast<double>(num_keys) * entry_bytes / (1024.0 * 1024.0)) / r.elapsed_sec;
    ComputePercentiles(lats, &r);
    results.push_back(r);
  }

  // 4. Negative Point Read (readmissing — Bloom Filter showcase)
  const auto before = db->GetStats();
  {
    BenchResult r;
    r.name = "readmissing";
    r.ops = num_keys;
    std::vector<double> lats;
    lats.reserve(num_keys);
    ReadOptions ro;
    std::string val;
    auto t_start = Clock::now();
    for (size_t i = 0; i < num_keys; ++i) {
      // Interleave 17-byte misses with real keys. File-boundary gaps can be range-pruned.
      std::string missing_key = MakeKey(i) + "!";
      auto op0 = Clock::now();
      s = db->Get(ro, missing_key, &val);
      auto op1 = Clock::now();
      if (!s.IsNotFound()) {
        std::cerr << "Unexpected found key in readmissing\n";
        return 1;
      }
      lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
    }
    auto t_end = Clock::now();
    r.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
    r.mb_per_sec = (static_cast<double>(num_keys) * 17.0 / (1024.0 * 1024.0)) / r.elapsed_sec;
    ComputePercentiles(lats, &r);
    results.push_back(r);
  }
  const auto after = db->GetStats();
  const auto rejected = after.bloom_rejects - before.bloom_rejects;
  const auto block_requests = (after.cache_hits - before.cache_hits) +
                              (after.cache_misses - before.cache_misses);

  // 5. Ordered Range Scan (1,000 scans x 100 keys)
  {
    const size_t num_scans = 1000;
    const size_t scan_len = 100;
    std::mt19937_64 rng(999);
    std::uniform_int_distribution<uint64_t> dist(0, num_keys > scan_len ? num_keys - scan_len : 0);

    BenchResult r;
    r.name = "rangescan (100 keys)";
    r.ops = num_scans;
    std::vector<double> lats;
    lats.reserve(num_scans);
    ReadOptions ro;
    size_t total_scanned = 0;
    auto t_start = Clock::now();
    for (size_t i = 0; i < num_scans; ++i) {
      auto op0 = Clock::now();
      auto it = db->NewIterator(ro);
      it->Seek(MakeKey(dist(rng)));
      for (size_t j = 0; j < scan_len && it->Valid(); ++j, it->Next()) {
        ++total_scanned;
      }
      auto op1 = Clock::now();
      if (!it->status().ok() || total_scanned != (i + 1) * scan_len) {
        std::cerr << "Short or corrupt range scan: " << it->status().ToString() << "\n";
        return 1;
      }
      lats.push_back(std::chrono::duration<double, std::micro>(op1 - op0).count());
    }
    auto t_end = Clock::now();
    r.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
    r.mb_per_sec = (static_cast<double>(total_scanned) * entry_bytes / (1024.0 * 1024.0)) / r.elapsed_sec;
    ComputePercentiles(lats, &r);
    results.push_back(r);
  }

  // 6. Multi-threaded 4-thread Mixed (80% Read / 20% Write)
  {
    const int num_threads = 4;
    const size_t ops_per_thread = num_keys / 4;
    std::vector<std::vector<double>> thread_lats(num_threads);
    std::atomic<bool> failed{false};

    auto t_start = Clock::now();
    std::vector<std::thread> workers;
    for (int t = 0; t < num_threads; ++t) {
      workers.emplace_back([&, t]() {
        std::mt19937_64 rng(2026 + t * 97);
        std::uniform_int_distribution<uint64_t> key_dist(0, num_keys - 1);
        thread_lats[t].reserve(ops_per_thread);
        std::string val;
        ReadOptions ro;
        WriteOptions wo;
        for (size_t i = 0; i < ops_per_thread; ++i) {
          uint64_t k = key_dist(rng);
          auto op0 = Clock::now();
          Status st;
          if ((i % 5) == 0) {
            st = db->Put(wo, MakeKey(k), values[(i + t) & 1023]);
          } else {
            st = db->Get(ro, MakeKey(k), &val);
          }
          auto op1 = Clock::now();
          if (!st.ok()) failed.store(true);
          thread_lats[t].push_back(
              std::chrono::duration<double, std::micro>(op1 - op0).count());
        }
      });
    }
    for (auto& w : workers) w.join();
    auto t_end = Clock::now();
    if (failed.load()) {
      std::cerr << "mixed_mt encountered an error!\n";
      return 1;
    }

    BenchResult r;
    r.name = "mixed_mt (4T 80R/20W)";
    r.ops = num_threads * ops_per_thread;
    r.elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
    r.mb_per_sec = (static_cast<double>(r.ops) * entry_bytes / (1024.0 * 1024.0)) / r.elapsed_sec;
    std::vector<double> all_lats;
    all_lats.reserve(r.ops);
    for (const auto& tl : thread_lats) {
      all_lats.insert(all_lats.end(), tl.begin(), tl.end());
    }
    ComputePercentiles(all_lats, &r);
    results.push_back(r);
  }

  const auto st = db->GetStats();
  if (json) {
    PrintJson(opts, num_keys, results, st, rejected, block_requests);
    return 0;
  }
  PrintResults(opts, results);
  const uint64_t cache_total = st.cache_hits + st.cache_misses;
  const double hit_pct =
      cache_total > 0 ? 100.0 * static_cast<double>(st.cache_hits) / cache_total : 0.0;
  std::cout << "  Cache Hit Rate  : " << std::fixed << std::setprecision(2)
            << hit_pct << "% (" << st.cache_hits << " hits / " << st.cache_misses
            << " misses)\n";
  std::cout << "  Bloom Rejects   : " << rejected
            << " / " << num_keys << " negative queries rejected by a filter\n";
  std::cout << "  Compactions Run : " << st.compactions_completed << " ("
            << (st.bytes_compacted / (1024.0 * 1024.0)) << " MiB input + output)\n\n";

  return 0;
}
