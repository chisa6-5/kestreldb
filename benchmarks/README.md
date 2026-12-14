# Benchmark notebook

The benchmark asks what changes when one read optimization is removed. The
[sample set](results/windows-gcc.json) contains all 15 runs, with six workloads per run,
from revision `c124527`. Each run creates a fresh directory. The driver rotates which
configuration goes first. No outliers are removed.

## Reproduce

From the repository root with a Release build, run the benchmark individually
or use the optional Python 3 driver for the full comparison.

```sh
./build/kestreldb-bench 100000
./build/kestreldb-bench 100000 --no-bloom --json
./build/kestreldb-bench 100000 --no-cache --json
python3 benchmarks/compare.py ./build/kestreldb-bench --runs 5 --keys 100000 --output runs.json
```

On a multi-configuration Windows build, use `build/Release/kestreldb-bench.exe`.
The engine and benchmark are C++20 and require no Python runtime.

## Results

Intel Core i7-14650HX, Windows 11 x86-64, MinGW-w64 GCC 16.1.0,
CMake Release (`-O3 -DNDEBUG`), 100,000 keys, single client thread unless specified.
The table reports the median throughput across five runs of each configuration.
The last column is the median of the five per-run p99 latencies with both optimizations.

| Operation | Both enabled, ops/s | No Bloom, ops/s | No block cache, ops/s | Both enabled, p99 (µs) |
| --- | ---: | ---: | ---: | ---: |
| Sequential put | 278,788 | 274,376 | 279,642 | 11 |
| Shuffled overwrite | 245,657 | 243,537 | 250,415 | 12 |
| Random point read | 713,313 | 721,012 | 83,167 | 12 |
| Missing key | 3,542,582 | 1,313,836 | 2,698,473 | 1 |
| Scan 100 keys | 98,135 | 98,551 | 22,126 | 22 |
| Four threads, 80% reads | 641,758 | 626,932 | 286,581 | 67 |

With the block cache on, removing the filter raised data-block cache probes from
**810 to 99,997** per 100,000 misses. Three absent keys fell outside the live file
ranges. The 99,187 remaining lookups were rejected by a filter. Cache probes count
requests inside KestrelDB, including hits. They do not measure physical device I/O.

For positive point reads the filter added a small amount of work in this run.
The working set fits in the 32 MiB block cache, which favors repeated reads.
Disabling the engine cache leaves the OS page cache in place.

## Method

1. Insert 16-byte keys sequentially, then overwrite the same keys in seeded
   random order. Each value comes from a pool of 1,024 structured 100-byte
   strings. The WAL is enabled with `sync=false`. Writes include log append and
   stdio flush. They do not wait for a per-operation fsync.
2. Flush and compact outside the measured windows. The defaults here are
   4 MiB write buffers, FastLZ, 10 bits per key and a 32 MiB, 16-shard cache.
   The library default cache size is 16 MiB.
3. Issue 100,000 uniform random hits with replacement, then query 100,000
   absent 17-byte keys by appending `!` to each stored key. This order warms
   the cache before the misses. Background work and OS scheduling can vary.
4. Run 1,000 scans with random starting positions. One scan operation creates
   an iterator and advances through 100 entries. Throughput in MiB/s is a
   logical key-plus-value rate. The loop does not copy every value to the client.
5. Run four clients with independent seeded random sequences. Each thread
   performs one put and four reads per group of five. Overall throughput
   includes thread creation. Latency percentiles pool individual operations.

Latency uses `std::chrono::steady_clock`. Some single operations finish within
one clock tick and record 0 µs. Use aggregate elapsed time for throughput.
This is a small in-process workload. It does not measure cold storage, full
durability throughput, long-term write amplification or other engines.
