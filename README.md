<div align="center">

# KestrelDB

**A High-Performance, Zero-Dependency Embedded LSM-Tree Storage Engine in Modern C++20**

[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square&logo=cplusplus&logoColor=white)](https://en.cppreference.com/w/cpp/20)
[![Dependencies](https://img.shields.io/badge/Dependencies-Zero-2ea44f?style=flat-square)]()
[![License](https://img.shields.io/badge/License-MIT-blue?style=flat-square)](LICENSE)
[![Platforms](https://img.shields.io/badge/Platforms-Linux%20%7C%20macOS%20%7C%20Windows-informational?style=flat-square)](docs/ci.yml)

[English](README.md) · [简体中文](README_CN.md) · [Architecture Spec](docs/architecture.md)

</div>

---

**KestrelDB** is a persistent, embedded key-value storage engine built from scratch in **modern C++20** with **zero external dependencies**. Modeled after the core storage architecture of RocksDB and LevelDB, it delivers **>230K writes/sec**, **~700K point reads/sec**, **3.48M Bloom-filtered negative lookups/sec**, and **~989 MB/s ordered range scans**, complete with crash-safe Write-Ahead Logging, MVCC snapshots, background leveled compaction, and built-in LZ77 block compression.

---

## Core Engineering Highlights

| Subsystem | Implementation Details |
| :--- | :--- |
| **In-Memory Write Buffer** | Bump-pointer `Arena` allocator + lock-free-read `SkipList` (`acquire`/`release` atomics) with O(1) memory accounting |
| **Durability & Crash Recovery** | 32 KiB block-framed **Write-Ahead Log (`.wal`)** & **`MANIFEST`** protected by masked **Castagnoli CRC32C**; tolerates torn tail writes on power loss |
| **MVCC & Snapshots** | 56-bit monotonic sequence numbers packed into `InternalKey`; point-in-time `Snapshot` isolation survives flushes & compactions |
| **Immutable SSTables (`.sst`)** | Prefix-compressed 4 KiB Data Blocks with binary-searchable restart points, per-block CRC32C verification, and 48-byte fixed magic Footer |
| **Zero-Dep Compression** | Built-in **FastLZ77** hash-table block compressor with automatic raw fallback for incompressible payloads |
| **Bloom Filters** | Kirsch-Mitzenmacher double-hashing Bloom filters (10 bits/key -> **99.19%** negative lookup rejection with zero disk I/O) |
| **Block Cache** | 16-shard thread-safe **Sharded LRU Cache** keyed by `(file_number, block_offset)` to eliminate lock contention under parallel reads |
| **Leveled Compaction** | Dedicated background worker thread performing L0->L1->Lk merges, non-overlapping L1+ key-range invariants, and snapshot-safe tombstone GC |
| **Tooling & Verification** | Interactive REPL (`kestreldb-cli`), YCSB-style latency benchmark (`kestreldb-bench`), 16-test unit/crash/stress suite, and 4-platform GitHub Actions CI |

---

## System Architecture

```mermaid
flowchart TB
    Client["Client Application / CLI"]

    subgraph WritePath["Write Path (Append-Only & Atomic)"]
        WB["WriteBatch + Sequence Assignment"]
        WAL["Write-Ahead Log (.wal)<br/>32 KiB Blocks + CRC32C"]
        MEM["Active MemTable<br/>Arena + Lock-Free-Read SkipList"]
        IMM["Immutable MemTable<br/>(Frozen for Background Flush)"]
    end

    subgraph ReadAccel["Read Acceleration Layer"]
        CACHE["16-Shard Thread-Safe LRU Block Cache"]
        BLOOM["Per-SSTable Bloom Filters<br/>(Kirsch-Mitzenmacher Double Hash)"]
    end

    subgraph Storage["On-Disk Leveled LSM-Tree"]
        L0["Level 0: Overlapping SSTables<br/>(Flushed Directly from MemTable)"]
        L1["Level 1: Non-Overlapping Sorted SSTables<br/>(Budget: 10 MiB)"]
        L2["Level 2..6: Exponentially Scaled Levels<br/>(10x per Level, FastLZ77 + Prefix Compression)"]
        MAN["CURRENT -> MANIFEST-xxxxxx<br/>(Atomic VersionSet Metadata Log)"]
    end

    BG["Background Compaction & Flush Thread<br/>(K-Way MergingIterator + Snapshot-Safe GC)"]

    Client -->|"Put / Delete / WriteBatch"| WB
    WB -->|"1. Durable Append"| WAL
    WB -->|"2. In-Memory Insert"| MEM
    MEM -->|"Freeze >= 4 MiB"| IMM
    IMM -->|"Flush SSTable"| BG
    BG -->|"Install VersionEdit"| MAN
    BG -->|"Write L0 / Compact L0->L1->Lk"| L0
    L0 -->|"Leveled Compaction"| L1 --> L2

    Client -->|"Get / Snapshot / Range Scan"| MEM
    Client -.->|"Miss"| IMM
    Client -.->|"O(log F) Binary Search"| BLOOM
    BLOOM -.->|"May Match"| CACHE
    CACHE -.->|"Cache Miss + CRC32C Check"| L0
    CACHE -.-> L1
    CACHE -.-> L2
```

For full binary layout specifications (SSTable footer, prefix-compressed block entries, WAL fragmentation, and compaction invariants), see [docs/architecture.md](docs/architecture.md).

---

## Benchmarks

Measured on **Intel Core i7-14650HX** (Windows 11, GCC 16.1.0 `-std=c++20 -O3`, 100,000 entries, 16-byte keys, 100-byte structured payloads, FastLZ77 compression + 10-bit Bloom filters + 32 MiB 16-shard LRU cache):

| Workload | Throughput (ops/sec) | Bandwidth (MB/s) | p50 (us) | p95 (us) | p99 (us) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `fillseq` (Sequential Write) | **230,986** | 25.55 | 3.00 | 6.00 | 9.00 |
| `fillrandom` (Random Write + Flushes) | **227,631** | 25.18 | 3.00 | 7.00 | 9.00 |
| `readrandom` (Random Point Read) | **694,879** | 76.87 | 1.00 | 2.00 | 14.00 |
| `readmissing` (In-Range Bloom Reject) | **3,483,228** | 53.15 | 0.00 | 1.00 | 1.00 |
| `rangescan` (100-Key Ordered Scan) | **89,413** | **989.15** | 10.00 | 14.00 | 35.00 |
| `mixed_mt` (4 Threads, 80%R / 20%W) | **571,945** | 63.27 | 3.00 | 25.00 | 76.00 |

- **Bloom Filter Efficacy**: `99,187 / 100,000` (**99.19%**) in-range missing key lookups short-circuited without reading a single Data Block from disk.
- **Block Cache Hit Rate**: **87.46%** across randomized SSTable reads.
- **Compaction Activity**: 17 live compactions executed seamlessly (`77.17 MiB` rewritten) with zero read errors.

---

## Quick Start

### Build with CMake (Linux / macOS / Windows)

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

### Build with GNU Make

```bash
make -j
make test
make bench
```

---

## C++20 Embedded API Example

```cpp
#include <iostream>
#include <memory>
#include <string>

#include "kestreldb/db.h"

int main() {
  kestreldb::Options opts;
  opts.create_if_missing = true;
  opts.bloom_bits_per_key = 10;
  opts.compression = kestreldb::CompressionType::kFastLZ;

  std::unique_ptr<kestreldb::DB> db;
  if (!kestreldb::DB::Open(opts, "./my_store", &db).ok()) {
    return 1;
  }

  // 1. Single Put & Atomic WriteBatch
  db->Put({}, "user:1001", "Alice");

  kestreldb::WriteBatch batch;
  batch.Put("user:1002", "Bob");
  batch.Put("user:1003", "Charlie");
  batch.Delete("user:1001");
  db->Write({.sync = true}, batch);

  // 2. MVCC Point-in-Time Snapshot Isolation
  const kestreldb::Snapshot* snap = db->GetSnapshot();
  db->Put({}, "user:1002", "Bob (Updated)");

  std::string historical, latest;
  db->Get({.snapshot = snap}, "user:1002", &historical);  // "Bob"
  db->Get({}, "user:1002", &latest);                      // "Bob (Updated)"
  db->ReleaseSnapshot(snap);

  // 3. Ordered Range Scan
  auto it = db->NewIterator({});
  for (it->Seek("user:"); it->Valid() && it->key().starts_with("user:"); it->Next()) {
    std::cout << it->key().ToString() << " => " << it->value().ToString() << "\n";
  }
  return 0;
}
```

---

## Interactive CLI REPL

```text
$ ./build/kestreldb-cli ./demo_db

 _  __         _            _ ____  ____
| |/ /___  ___| |_ _ __ ___| |  _ \| __ )
| ' // _ \/ __| __| '__/ _ \ | | | |  _ \
| . \  __/\__ \ |_| | |  __/ | |_| | |_) |
|_|\_\___||___/\__|_|  \___|_|____/|____/

  KestrelDB v1.0 — Embedded LSM-Tree Storage Engine (C++20)

kestrel> put engine kestreldb
OK
kestrel> snap
Captured snapshot #1 (seq=1)
kestrel> put engine kestreldb_v2
OK
kestrel> snapget 1 engine
[snap #1] "kestreldb"
kestrel> flush
Flushed to L0.
kestrel> stats
+--------------------------------------------------+
|            KestrelDB Engine Telemetry            |
+--------------------------------------------------+
  Latest Sequence : 2
  Flushes         : 1
  Level   Files    Size (KiB)
  L0     1        0.17
```

---

## Project Layout

```text
kestreldb/
├── include/kestreldb/    # Public C++20 API (DB, Options, Slice, Status, WriteBatch, Iterator, Snapshot)
├── src/
│   ├── util/             # Castagnoli CRC32C, Varint Coding, Arena, BloomFilter, Sharded LRU, FastLZ77
│   ├── table/            # Prefix-Compressed BlockBuilder/Block, SSTable Builder/Reader, K-Way Merger
│   └── db/               # Lock-Free-Read SkipList, MemTable, 32KiB Framed WAL, VersionSet/Manifest, Compaction, DBImpl
├── cli/                  # Interactive REPL binary (kestreldb-cli)
├── benchmarks/           # YCSB-inspired throughput & tail-latency benchmark suite (kestreldb-bench)
├── tests/                # 4 test suites (16 tests: util, SSTable/CRC, WAL/SkipList, MVCC/Crash/Compaction/MT-stress)
└── docs/                 # On-disk format specification & cross-platform CI template (ci.yml)
```

---

## License

Released under the [MIT License](LICENSE).
