# KestrelDB Architecture & On-Disk Format Specification

This document describes the internal architecture, concurrency model, compaction invariants, and binary on-disk formats of **KestrelDB**.

---

## 1. Storage Engine Overview

KestrelDB implements a **Log-Structured Merge-Tree (LSM-Tree)** optimized for high write throughput, predictable tail latency, and crash-safe durability with zero third-party dependencies.

### Write Path
1. Every `Put`, `Delete`, or `WriteBatch` is assigned a monotonically increasing 56-bit `SequenceNumber`.
2. The mutation batch is serialized into a single CRC32C-checksummed record and appended to the active **Write-Ahead Log (`.wal`)**. If `WriteOptions::sync == true`, the WAL is flushed via `fsync` / `_commit`.
3. Entries are inserted into the active **MemTable** (an `Arena`-backed lock-free-read `SkipList`) ordered by `InternalKey`.
4. When `MemTable::ApproximateMemoryUsage() >= Options::write_buffer_size`, the active MemTable is frozen into `imm_`, a fresh WAL & MemTable are allocated, and the background worker thread flushes `imm_` to a Level-0 SSTable (`0000xx.sst`) without blocking concurrent reads or writes.

### Read Path & MVCC Isolation
A point lookup `Get(key)` at snapshot sequence `S` constructs a stack-allocated `LookupKey(key, S)` and probes in strict recency order:
1. Active `MemTable` (lock-free `SkipList` lookup via `acquire`/`release` pointers)
2. Immutable `ImmMemTable` (if a flush is in progress)
3. Level 0 SSTables (searched newest `file_number` to oldest, filtered by `[smallest, largest]` key range and **Bloom Filter**)
4. Levels `1 .. N-1` (strictly non-overlapping sorted files: `O(log F)` binary search selects at most **one** candidate SSTable per level, followed by **Bloom Filter** short-circuiting and **Sharded LRU Block Cache** lookup)

Readers pin `std::shared_ptr<const MemTable>` and `std::shared_ptr<const Version>` under a short mutex acquisition, then perform all SkipList traversal, Bloom probing, cache lookups, and disk I/O completely lock-free.

---

## 2. InternalKey & MVCC Ordering

```text
+-----------------------+------------------------------+
|  user_key (N bytes)   |  (sequence << 8) | type (8B) |
+-----------------------+------------------------------+
  type: 0x00 = kTypeDeletion (tombstone), 0x01 = kTypeValue
```

`InternalKeyComparator` sorts by:
1. `user_key` **ascending** (bytewise lexicographical)
2. `trailer = (sequence << 8) | type` **descending** (newest mutation appears **first**)

Seeking to `(user_key, (snapshot_seq << 8) | kTypeValue)` lands directly on the newest version visible at `snapshot_seq`.

---

## 3. SSTable (`.sst`) Binary Layout

```text
+-------------------------------------------------------+
| Data Block 0  | comp_type (1B) | masked_crc32c (4B)   |
+-------------------------------------------------------+
| Data Block 1  | comp_type (1B) | masked_crc32c (4B)   |
+-------------------------------------------------------+
| ...                                                   |
+-------------------------------------------------------+
| Filter Block  | kNone (1B)     | masked_crc32c (4B)   |
|  (Kirsch-Mitzenmacher Double-Hashing Bloom Filter)    |
+-------------------------------------------------------+
| Index Block   | kNone (1B)     | masked_crc32c (4B)   |
|  (last_internal_key -> varint BlockHandle(off, size)) |
+-------------------------------------------------------+
| Fixed 48-byte Footer                                  |
|  [filter_handle | index_handle | zero pad | MAGIC 8B] |
+-------------------------------------------------------+
  MAGIC = 0x4B45535452454C31ULL ("KESTREL1")
```

### Data Block Prefix Compression
Within each 4 KiB Data Block, adjacent keys share common prefixes and are delta-encoded:
```text
Entry:   [shared: varint32][non_shared: varint32][val_len: varint32][key_delta][value]
Trailer: [restart_offset_0: fixed32] ... [restart_offset_{R-1}: fixed32][num_restarts: fixed32]
```
Every `block_restart_interval` (default 16) keys emits a full key (`shared = 0`) recorded in the restart array, enabling `O(log R)` binary search inside the block without decompressing earlier keys.

### Built-in FastLZ77 Block Compression
When `Options::compression == CompressionType::kFastLZ`, each Data Block is compressed with a zero-dependency 12-bit hash-table LZ77 encoder. If compression achieves less than 12.5% space reduction (e.g., encrypted or random data), KestrelDB automatically falls back to `CompressionType::kNone` to eliminate expansion overhead.

---

## 4. Write-Ahead Log (`.wal`) & Manifest Framing

Both `.wal` files and `MANIFEST-xxxxxx` files share a 32 KiB block-framed log format:
```text
Block (32,768 bytes):
  +------------------+-------------+----------+----------------------+
  | masked_crc32c 4B | length 2B   | type 1B  | payload (length B)   |
  +------------------+-------------+----------+----------------------+
  type: 1 = Full, 2 = First, 3 = Middle, 4 = Last
```
- Payloads larger than a single 32 KiB block are seamlessly split across `First -> Middle* -> Last` fragments.
- On crash recovery, `wal::Reader` validates every fragment's Castagnoli CRC32C checksum and safely discards any torn/truncated tail record without losing previously committed writes.
- `CURRENT` is updated atomically via write-to-temp + `fsync` + rename to point to the active `MANIFEST`.

---

## 5. Leveled Compaction Invariants

- **L0** allows overlapping SSTables flushed directly from MemTables. When `|L0| >= l0_compaction_trigger` (default 4), L0 files are merged with overlapping L1 files into fresh non-overlapping L1 SSTables.
- **L1 .. L6** enforce strict non-overlapping user-key ranges sorted by `smallest`, with exponential size budgets:
  `budget(L_k) = l1_max_bytes * 10^(k - 1)`.
- **User-key boundary invariant**: Output SSTable rotation at `max_file_size` never splits multiple MVCC versions of the same `user_key` across two files.
- **Snapshot-safe garbage collection**:
  - Obsolete versions of a key with `seq < newest_visible_to_oldest_snapshot` are pruned.
  - Deletion tombstones are dropped **only** when compacting into a bottommost range with no overlapping files in deeper levels AND `tombstone_seq <= smallest_active_snapshot`.
