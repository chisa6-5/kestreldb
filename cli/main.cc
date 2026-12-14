#include <chrono>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "kestreldb/db.h"

using namespace kestreldb;

namespace {

void PrintBanner(const std::string& path) {
  std::cout << R"BANNER(
 _  __         _            _ ____  ____
| |/ /___  ___| |_ _ __ ___| |  _ \| __ )
| ' // _ \/ __| __| '__/ _ \ | | | |  _ \
| . \  __/\__ \ |_| | |  __/ | |_| | |_) |
|_|\_\___||___/\__|_|  \___|_|____/|____/
)BANNER" << "\n";
  std::cout << "  KestrelDB v1.0 — Embedded LSM-Tree Storage Engine (C++20)\n";
  std::cout << "  Opened database: " << path << "\n";
  std::cout << "  Type 'help' for commands, 'quit' to exit.\n\n";
}

void PrintHelp() {
  std::cout << "Commands:\n"
            << "  put <key> <value>        Insert or update a key-value pair\n"
            << "  get <key>                Lookup a key\n"
            << "  del <key>                Delete a key (writes tombstone)\n"
            << "  scan [prefix]            Scan all keys (or keys matching prefix)\n"
            << "  snap                     Capture an MVCC point-in-time snapshot\n"
            << "  snapget <id> <key>       Read key as of snapshot <id>\n"
            << "  snapdrop <id>            Release snapshot <id>\n"
            << "  flush                    Force flush active MemTable to L0 SSTable\n"
            << "  compact                  Run full leveled compaction across LSM levels\n"
            << "  stats                    Display LSM level layout & telemetry\n"
            << "  bench <N>                Quick write/read throughput test for N keys\n"
            << "  quit / exit              Close DB cleanly and exit\n";
}

void PrintStats(const DBStats& st) {
  const uint64_t cache_total = st.cache_hits + st.cache_misses;
  const double hit_rate =
      cache_total > 0 ? (100.0 * static_cast<double>(st.cache_hits) / cache_total) : 0.0;

  std::cout << "\n+--------------------------------------------------+\n";
  std::cout << "|            KestrelDB Engine Telemetry            |\n";
  std::cout << "+--------------------------------------------------+\n";
  std::cout << "  Latest Sequence : " << st.latest_sequence << "\n";
  std::cout << "  Total Writes    : " << st.total_writes << "\n";
  std::cout << "  Total Reads     : " << st.total_reads << "\n";
  std::cout << "  MemTable Usage  : " << (st.memtable_bytes / 1024.0) << " KiB\n";
  std::cout << "  Block Cache     : " << st.cache_hits << " hits / "
            << st.cache_misses << " misses (" << std::fixed << std::setprecision(1)
            << hit_rate << "% hit)\n";
  std::cout << "  Bloom Rejects   : " << st.bloom_rejects << "\n";
  std::cout << "  Flushes         : " << st.flushes_completed << "\n";
  std::cout << "  Compactions     : " << st.compactions_completed << " ("
            << (st.bytes_compacted / 1024.0) << " KiB)\n";
  std::cout << "\n  Level   Files    Size (KiB)\n";
  std::cout << "  -----   -----    ----------\n";
  for (const auto& lv : st.levels) {
    if (lv.num_files > 0 || lv.level < 3) {
      std::cout << "  L" << std::left << std::setw(6) << lv.level << std::setw(9)
                << lv.num_files << std::fixed << std::setprecision(2)
                << (lv.total_bytes / 1024.0) << "\n";
    }
  }
  std::cout << "\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::string db_path = (argc > 1) ? argv[1] : "./kestreldb_data";

  Options opts;
  opts.create_if_missing = true;
  std::unique_ptr<DB> db;
  Status s = DB::Open(opts, db_path, &db);
  if (!s.ok()) {
    std::cerr << "Error opening DB: " << s.ToString() << "\n";
    return 1;
  }

  PrintBanner(db_path);

  std::map<int, const Snapshot*> snapshots;
  int next_snap_id = 1;

  std::string line;
  while (true) {
    std::cout << "kestrel> " << std::flush;
    if (!std::getline(std::cin, line)) break;

    std::istringstream iss(line);
    std::string cmd;
    if (!(iss >> cmd)) continue;

    if (cmd == "quit" || cmd == "exit") {
      break;
    } else if (cmd == "help") {
      PrintHelp();
    } else if (cmd == "put") {
      std::string key;
      if (!(iss >> key)) {
        std::cout << "Usage: put <key> <value>\n";
        continue;
      }
      std::string val;
      std::getline(iss >> std::ws, val);
      s = db->Put(WriteOptions{}, key, val);
      std::cout << (s.ok() ? "OK\n" : ("ERR: " + s.ToString() + "\n"));
    } else if (cmd == "get") {
      std::string key;
      if (!(iss >> key)) {
        std::cout << "Usage: get <key>\n";
        continue;
      }
      std::string val;
      s = db->Get(ReadOptions{}, key, &val);
      if (s.ok()) {
        std::cout << "\"" << val << "\"\n";
      } else if (s.IsNotFound()) {
        std::cout << "(nil)\n";
      } else {
        std::cout << "ERR: " << s.ToString() << "\n";
      }
    } else if (cmd == "del") {
      std::string key;
      if (!(iss >> key)) {
        std::cout << "Usage: del <key>\n";
        continue;
      }
      s = db->Delete(WriteOptions{}, key);
      std::cout << (s.ok() ? "OK\n" : ("ERR: " + s.ToString() + "\n"));
    } else if (cmd == "scan") {
      std::string prefix;
      iss >> prefix;
      auto it = db->NewIterator(ReadOptions{});
      if (prefix.empty()) {
        it->SeekToFirst();
      } else {
        it->Seek(prefix);
      }
      size_t count = 0;
      for (; it->Valid(); it->Next()) {
        if (!prefix.empty() && !it->key().starts_with(prefix)) break;
        std::cout << "  " << it->key().ToString() << " => \""
                  << it->value().ToString() << "\"\n";
        ++count;
      }
      std::cout << "(" << count << " keys)\n";
    } else if (cmd == "snap") {
      const Snapshot* snap = db->GetSnapshot();
      int id = next_snap_id++;
      snapshots[id] = snap;
      std::cout << "Captured snapshot #" << id << " (seq=" << snap->sequence()
                << ")\n";
    } else if (cmd == "snapget") {
      int id = 0;
      std::string key;
      if (!(iss >> id >> key) || snapshots.find(id) == snapshots.end()) {
        std::cout << "Usage: snapget <valid_snap_id> <key>\n";
        continue;
      }
      ReadOptions ro;
      ro.snapshot = snapshots[id];
      std::string val;
      s = db->Get(ro, key, &val);
      if (s.ok()) {
        std::cout << "[snap #" << id << "] \"" << val << "\"\n";
      } else if (s.IsNotFound()) {
        std::cout << "[snap #" << id << "] (nil)\n";
      } else {
        std::cout << "ERR: " << s.ToString() << "\n";
      }
    } else if (cmd == "snapdrop") {
      int id = 0;
      if (!(iss >> id) || snapshots.find(id) == snapshots.end()) {
        std::cout << "Usage: snapdrop <valid_snap_id>\n";
        continue;
      }
      db->ReleaseSnapshot(snapshots[id]);
      snapshots.erase(id);
      std::cout << "Released snapshot #" << id << "\n";
    } else if (cmd == "flush") {
      s = db->Flush();
      std::cout << (s.ok() ? "Flushed to L0.\n" : ("ERR: " + s.ToString() + "\n"));
    } else if (cmd == "compact") {
      s = db->CompactAll();
      std::cout << (s.ok() ? "Compaction complete.\n"
                           : ("ERR: " + s.ToString() + "\n"));
    } else if (cmd == "stats") {
      PrintStats(db->GetStats());
    } else if (cmd == "bench") {
      size_t n = 10000;
      iss >> n;
      auto t0 = std::chrono::steady_clock::now();
      for (size_t i = 0; i < n; ++i) {
        std::string k = "bench_key_" + std::to_string(i);
        std::string v = "payload_value_" + std::to_string(i);
        db->Put(WriteOptions{}, k, v);
      }
      auto t1 = std::chrono::steady_clock::now();
      std::string v;
      for (size_t i = 0; i < n; ++i) {
        std::string k = "bench_key_" + std::to_string(i);
        db->Get(ReadOptions{}, k, &v);
      }
      auto t2 = std::chrono::steady_clock::now();
      double w_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
      double r_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
      std::cout << "Wrote " << n << " keys in " << std::fixed << std::setprecision(1)
                << w_ms << " ms (" << (n * 1000.0 / w_ms) << " ops/s)\n";
      std::cout << "Read  " << n << " keys in " << r_ms << " ms ("
                << (n * 1000.0 / r_ms) << " ops/s)\n";
    } else {
      std::cout << "Unknown command '" << cmd << "'. Type 'help'.\n";
    }
  }

  for (auto& [id, snap] : snapshots) {
    db->ReleaseSnapshot(snap);
  }
  return 0;
}
