# How KestrelDB stores a key

The native library and the [browser lab](../lab/README.md) share the write path, index, compaction and recovery code. The native build uses OS files, an exclusive directory lock and a background worker by default. The lab runs in a single WebAssembly instance with a private in-memory filesystem and explicit compaction.

```mermaid
flowchart LR
  W["WriteBatch"] --> Log["WAL record"]
  Log --> M["Active MemTable"]
  M -->|rotate| I["Immutable MemTable"]
  I -->|flush| Zero["L0 · overlapping files"]
  Zero -->|merge| Deeper["L1+ · disjoint ranges per level"]
  Zero -.-> V["MANIFEST"]
  Deeper -.-> V
  R["Get at sequence S"] --> M
  R --> I
  R --> Select["Candidate files at S"]
  Select --> Filter["Bloom filter"]
  Filter -->|possible match| Index["Block index"]
  Index --> Cache["Sharded cache"]
  Cache -->|miss| File["SSTable data block"]
```

## 1. Publication and concurrency

A native DB acquires `LOCK` with an exclusive Windows file handle or POSIX `flock`. The file may remain after close. Ownership follows the handle. Share one DB across threads and release snapshots before closing it. `DestroyDB` recursively removes a directory and must only be used on a closed, disposable database.

The [writer](../src/db/db_impl.cc) serializes mutations under the DB mutex. It assigns a contiguous sequence interval to each nonempty `WriteBatch`, appends one logical WAL record unless disabled, then adds the entries to an arena-backed skip list. The published sequence advances only after the entire batch is installed. A reader with an earlier sequence cannot see a partial batch.

A write checks the buffer budget before appending. A nonempty table over budget becomes immutable and the writer rotates the WAL. One immutable table can await flush. If the next buffer fills before that flush finishes, writes wait. A new empty table can always accept its first batch, even if the arena allocation already exceeds the budget.

The background worker builds new SSTables outside the DB mutex. Installation appends and syncs a version edit before publishing the new version. With background work disabled, the foreground flusher holds the mutex through the build to prevent duplicate installation.

Readers briefly hold the DB mutex to pin the active and immutable MemTables, a file version and a sequence number. Skip-list pointers use acquire/release ordering. Cache operations lock one shard and SSTable seek/read pairs use a per-file mutex. Readers can finish against an old file version while the next one is installed.

## 2. The read path

An internal key is a byte string followed by a little-endian 64-bit tag.

```text
user_key | (sequence << 8) | type
            56 bits          8 bits
```

The [comparator](../src/db/internal_key.h) orders user bytes ascending, then the entire tag descending. Type 0 is a deletion and type 1 is a value. Seeking to `(key, S, 1)` selects the newest mutation visible at snapshot sequence `S`.

1. Search the active MemTable and then the immutable one, if present.
2. Consider L0 files with overlapping key ranges, newest file number first.
3. Binary-search each deeper level for at most one candidate file. The files within each such level have disjoint user-key ranges.
4. For each candidate, probe its Bloom filter before searching the index. A possible match can require a data block. A visible tombstone terminates the search just as a visible value does.

`ReadOptions::trace` points to a caller-owned [ReadTrace](../include/kestreldb/diagnostics.h). Every `Get` resets it. A probe reports the source, visible sequence, result and block source. Range-pruned files have no probe. The `file` label means the engine requested a file read, which may hit the OS page cache. `GetLiveFiles()` copies bounds and sizes from a pinned version without scanning values. Separate API calls can observe different versions under concurrent writes.

## 3. SSTable layout

All fixed-width integers use little-endian encoding. Each data block and each metadata block has a five-byte trailer. The masked CRC32C covers the stored block bytes and the compression byte.

```text
data block 0    | compression u8 | masked CRC32C u32
...             |                |
data block N    | compression u8 | masked CRC32C u32
optional filter | 0              | masked CRC32C u32
index           | 0              | masked CRC32C u32
footer          | 48 bytes
```

- **Data.** A decoded block is a stream of entries followed by restart offsets and their count. Each entry holds three varint32 lengths (shared prefix, unshared suffix, value), the key suffix and the value. Each restart stores a full key. With the default interval of 16, a seek binary-searches restarts and then scans within a short region. The default block target is 4 KiB.
- **Compression.** The [LZ77 codec](../src/util/compression.cc) prefixes the decoded length as a varint32. Literal runs store 1–128 bytes. Matches use lengths 4–131 and a 16-bit backward distance. The builder keeps compressed data only when it beats its one-eighth savings threshold.
- **Filter.** A per-file Bloom bitset uses distinct user keys and double hashing. The final byte stores the probe count. The default is 10 bits per key. A missing filter disables the early rejection.
- **Index.** Each entry maps a data block's last internal key to its offset and stored payload size, both varint64. A cache entry is keyed by file number and offset. Unverified reads do not populate the cache.
- **Footer.** Two encoded handles (filter, index) and padding occupy 40 bytes. The last eight bytes encode the magic value `0x4B45535452454C31`. See [format.cc](../src/table/format.cc) and [table_builder.cc](../src/table/table_builder.cc).

## 4. WAL, MANIFEST and recovery

The [log codec](../src/db/wal.cc) frames both logs in 32 KiB blocks. Each physical record stores a seven-byte header and a payload.

```text
masked CRC32C u32 | payload length u16 | type u8 | payload
```

The checksum covers type and payload. Types are 1 (full), 2 (first), 3 (middle) and 4 (last). A fragmented record uses one first fragment, zero or more middle fragments and one last fragment. If fewer than seven bytes remain at a block boundary the writer pads the remaining space.

A WAL batch contains the starting sequence (fixed64), count (fixed32) and the operations. Each operation has a one-byte type and a length-prefixed key. Puts also have a length-prefixed value. The length prefixes are varint32.

`CURRENT` names the active `MANIFEST-xxxxxx`. Its first record is a snapshot. Subsequent [version edits](../src/db/version_set.cc) record the active log number, next file number, flushed sequence and table additions or removals. Opening a store reconstructs the version and opens its live table indexes. It replays eligible WAL files in order, skipping sequences already installed in SSTables. Only after validation does it begin a fresh manifest. Recovered entries are flushed to L0 before the next active log is installed.

| Condition | Behavior |
| --- | --- |
| Incomplete final header, payload or fragment chain | Ignore the incomplete logical record. |
| Invalid fragment sequence or CRC mismatch in a complete record | Return corruption and stop recovery. |
| Missing active WAL, empty manifest or inconsistent table size | Fail the open. |
| Corrupt data block discovered during an iterator scan | Preserve the error through the level iterator and fail the compaction. |

The default WAL writer flushes stdio. With `sync=true` it additionally requests `fsync` or `_commit` before acknowledging a batch. With `disable_wal=true` unflushed writes may disappear on reopen, including after a clean close. A snapshot is an in-process read view and does not survive reopen.

The [recovery suite](../tests/test_recovery.cc) tests process exit without C++ destructors, truncated batches, checksum failures and concurrent flushes. The [browser experiment](https://chisa6-5.github.io/kestreldb/?lang=en#wal) truncates an actual virtual file after close. Neither models device caches or arbitrary power failure. In particular, POSIX directory entries are not explicitly synced after rename.

## 5. Compaction rules

- The default L0 trigger is four files. A step merges all current L0 files with overlapping L1 files. Higher levels select their largest file and overlapping destination files.
- The default L1 budget is 10 MiB. Each deeper level grows by a factor of ten. The last level has no further destination.
- [Output rotation](../src/db/compaction.cc) waits for a user-key boundary after the target file size is reached. A single key with many versions can exceed that target.
- A merge retains versions newer than the oldest pinned snapshot and the first visible version at or below it. It can discard a visible tombstone only if no deeper file overlaps the compaction range. Hidden older versions can then be discarded too.
- `CompactLevel(n)` runs one step without forcing a flush. `CompactAll()` flushes first and walks levels. It may leave a single file above empty lower levels. `bytes_compacted` counts input plus output bytes.
