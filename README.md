![KestrelDB · Embedded key-value storage in C++20](docs/assets/wordmark.svg)

<p align="center">
  <a href="https://github.com/chisa6-5/kestreldb/actions/workflows/ci.yml"><img alt="CI" src="https://github.com/chisa6-5/kestreldb/actions/workflows/ci.yml/badge.svg?branch=main"></a>
  &nbsp; <a href="https://chisa6-5.github.io/kestreldb/?lang=en"><strong>Open Engine Lab ↗</strong></a>
  &nbsp; · &nbsp; <a href="README_CN.md">简体中文</a>
  &nbsp; · &nbsp; <a href="docs/architecture.md">Storage format</a>
  &nbsp; · &nbsp; <a href="benchmarks/README.md">Benchmarks</a>
  &nbsp; · &nbsp; <a href="LICENSE">MIT</a>
</p>

**KestrelDB** is an embedded LSM-tree with a built-in read trace. A single `Get` can tell you which tables the Bloom filters ruled out, which version won, and whether its block came from a file or the cache. The C++20 library has no third-party runtime dependencies.

[![A lookup for sensor/0420 skips three SSTables and reads version 211 from L2. Open the interactive lab.](docs/assets/explorer-en.png)](https://chisa6-5.github.io/kestreldb/?lang=en)

## Three experiments in the browser

The [lab](lab/README.md) runs the same C++ engine as the CLI, compiled to WebAssembly. Files live in the tab's memory. Reload to reset the sample.

| Try this | What to watch |
| --- | --- |
| [Trace a read](https://chisa6-5.github.io/kestreldb/?lang=en) | The first read of `0420` rules out three tables and reads block offset 681 in L2. Press **Trace** again to see the cache hit. |
| [Read a deleted key](https://chisa6-5.github.io/kestreldb/?lang=en) | Select `0612`. The latest read stops at a tombstone. Switch to **Snapshot · 500** to recover the older value, then flush and compact with the snapshot pinned. |
| [Cut a write-ahead log](https://chisa6-5.github.io/kestreldb/?lang=en#wal) | Choose **1 byte short** and then **Complete log**. The same three mutations go from zero visible updates to all three. Each change truncates a file and reopens a separate database. |

[Download the offline ZIP](https://github.com/chisa6-5/kestreldb/archive/refs/heads/gh-pages.zip), extract it and open `index.html`. All code is embedded in that one file.

## Build and run

Use a C++20 compiler, CMake and a native build tool.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
./build/kestreldb-cli ./demo-db
```

Visual Studio places executables in `build/Release/`. With GNU Make and a POSIX shell, `make -j` and `make test` are also supported.

In a fresh database, run the following commands.

```text
put sensor:1 22
snap
put sensor:1 30
flush
compact 0
files
explain sensor:1 1
explain sensor:1
```

The first lookup uses snapshot 1. The latest value lives in the same data block.

```text
Read at sequence 1
  MemTable  miss
  L1 #5  value @1  file offset=0
"22"
Read at sequence 2
  MemTable  miss
  L1 #5  value @2  cache offset=0
"30"
```

## Embed the library

Install the headers, static library and CMake package into a local prefix. The [standalone example](examples/trace/main.cc) uses the installed package, writes an atomic batch, compacts L0 and reads both versions.

```sh
cmake --install build --config Release --prefix ./out
cmake -S examples/trace -B build/trace -DCMAKE_PREFIX_PATH="$PWD/out" -DCMAKE_BUILD_TYPE=Release
cmake --build build/trace --config Release
./build/trace/trace
```

In your application's CMake project, link the exported target.

```cmake
find_package(KestrelDB CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE KestrelDB::kestreldb)
```

Tracing is opt-in. A normal `Get` leaves the probe list unallocated. A traced `Get` resets the caller's trace and records only the sources it actually probes.

```cpp
kestreldb::ReadTrace trace;
std::string value;
auto status = db->Get({.trace = &trace}, "sensor:1", &value);
for (const auto& probe : trace.probes) {
  std::cout << probe.ResultName() << "  " << probe.BlockName() << '\n';
}
```

See the [DB interface](include/kestreldb/db.h), [options](include/kestreldb/options.h) and [trace format](include/kestreldb/diagnostics.h). Use a separate trace for each concurrent operation.

## What do the filters and cache buy?

Median operations per second across **five runs per configuration**, each using 100,000 keys on an Intel Core i7-14650HX with Windows 11 and GCC 16.1.0. The working set fits in the 32 MiB block cache. The WAL is on with `sync=false`.

| Workload | Both enabled | No Bloom | No block cache |
| --- | ---: | ---: | ---: |
| Random hit | 713,313 | 721,012 | 83,167 |
| Absent key | 3,542,582 | 1,313,836 | 2,698,473 |
| 100-key scan | 98,135 | 98,551 | 22,126 |

Bloom filters helped absent keys most. Across 100,000 misses they reduced data-block cache probes from 99,997 to 810. Positive reads ran slightly faster with the filter disabled on this workload.

[Method and p99 latency](benchmarks/README.md) · [All 15 raw runs](benchmarks/results/windows-gcc.json) · [Reproduction script](benchmarks/compare.py)

## Inside the engine

| Path | Implementation |
| --- | --- |
| Write | [Write batches](include/kestreldb/write_batch.h) append to a [CRC32C-framed WAL](src/db/wal.cc) before entering an arena-backed [skip list](src/db/skiplist.h). |
| Read | [Version selection](src/db/version_set.cc) searches overlapping L0 tables newest first, then at most one table per deeper level. [SSTables](src/table/table.cc) use Bloom filters, restart points and a sharded LRU cache. |
| Compaction | The [merge](src/db/compaction.cc) keeps versions needed by the oldest live snapshot and never splits one user key across output tables. Data blocks use [LZ77 compression](src/util/compression.cc) when it saves space. |
| Recovery | [Fault tests](tests/test_recovery.cc) cover corrupt WAL and manifest records, truncated batches, a lost log, damaged data blocks and reopening after a writer exits without running destructors. |

**Operating limits.** Share one native DB handle across threads. Native opens take an exclusive directory lock. Snapshots are handle-local and must be released before closing. The default write path flushes stdio but does not request a per-write filesystem sync. Use `{.sync = true}` for that. The tests cover process exit and file damage. Power-loss durability across devices and filesystems remains unverified. See the [architecture notes](docs/architecture.md).
