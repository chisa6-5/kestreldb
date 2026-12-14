# Engine Lab

The browser runs the same C++ library as the native CLI. The [adapter](bridge.cc) uses
Emscripten's in-memory filesystem and a single foreground writer. Each tab owns its
database. Refreshing discards it. No server or network connection is needed after loading.

## Build a standalone HTML file

With Emscripten 4.0.23 activated, CMake, Ninja, Python 3 and Node.js on PATH, run
these commands from the repository root.

```sh
emcmake cmake -S . -B build-web -G Ninja -DCMAKE_BUILD_TYPE=MinSizeRel
cmake --build build-web --target kestrel-lab --parallel
node lab/smoke.cjs build-web/kestrel-lab.js
python3 lab/pack.py build-web/kestrel-lab.js build-web/index.html
```

Open `build-web/index.html` directly. The page follows the browser language.
Use `?lang=zh` or `?lang=en` for a specific language and `#wal` for recovery.

## How the experiments work

- **Storage map.** Seed 500 even-numbered sensor keys, compact to L2 and pin
  sequence 500. Add one L1 generation, three overlapping L0 files and a final
  in-memory batch with a deletion. Small 512-byte blocks, a 1,740-byte target
  file size and three levels make the layout readable. The orange ticks are
  distinct buffered write IDs. Bars show inclusive file ranges, including
  gaps between stored keys. The engine reports all file sizes and bounds.
- **Read trace.** Each action finishes with one traced `Get`. A second lookup can
  hit the cache. Range-pruned files never enter the list of probes. Try 0420
  for a base-level hit, 0421 for a miss, 0612 for a tombstone or 0202 for an
  overwritten value. These are the initial conditions and can change with writes.
- **Compaction.** Flush rotates the log and installs an L0 table. Compact moves
  all L0 files into L1, or picks the largest L1 file if L0 is empty. It merges
  overlapping destination files. A pinned snapshot can keep old versions alive.
- **WAL recovery.** Each cut recreates a separate database, syncs an initial
  value, then writes a batch of three mutations including an 80,000-byte value.
  The adapter closes the DB, truncates the real WAL and calls `DB::Open`.
  This exercises the recovery parser. It cannot model disk, filesystem or
  power-loss guarantees. The native suite separately tests process exit.

The smoke test exercises both query paths, snapshot retention, compaction,
UTF-8 values and truncated headers and payloads around both 32 KiB boundaries.
