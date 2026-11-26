# LSM-Lite Architecture

## Overview

LSM-Lite is an embedded persistent key-value storage engine implementing the Log-Structured Merge-Tree (LSM-tree) architecture in C++17. Writes are converted into sequential appends to a Write-Ahead Log (WAL) paired with an ordered in-memory `std::map` MemTable, periodically flushed as immutable Sorted String Tables (SSTables) with companion Bloom filters, and periodically merged via size-triggered compaction.

## Component Map

- **`KVStore` (`include/lsm/kvstore.h`, `src/kvstore.cpp`)**: Public embedded API (`put`, `get`, `remove`, `rangeScan`, `flush`, `compact`, `close`), lifecycle orchestration, concurrency control, crash recovery, and metrics collection.
- **`WAL` (`include/lsm/wal.h`, `src/wal.cpp`)**: Checksummed binary Write-Ahead Log supporting three durability modes (`SyncMode::kNone`, `SyncMode::kFlush`, `SyncMode::kSync`), sequential replay, and safe tail truncation.
- **`MemTable` (`include/lsm/memtable.h`, `src/memtable.cpp`)**: Ordered `std::map<std::string, ValueEntry>` storing values, sequence numbers, tombstones, and approximate memory footprint tracking.
- **`SSTableBuilder` / `SSTableReader` (`include/lsm/sstable.h`, `src/sstable.cpp`)**: Immutable sorted disk files with per-record CRC32 checksums, sparse key-offset indexes, min/max key bounds, streaming iterators, and bounded point lookups.
- **`BloomFilter` (`include/lsm/bloom_filter.h`, `src/bloom_filter.cpp`)**: Double-hashed bit-array filter persisted in `.bloom` companion files with CRC32 payload validation.
- **`Manifest` (`include/lsm/manifest.h`, `src/manifest.cpp`)**: Atomic, CRC32-protected metadata file tracking active SSTables, sequence numbers, next SSTable ID, and `min_wal_id`.
- **`Compactor` (`include/lsm/compaction.h`, `src/compaction.cpp`)**: K-way min-heap merge across SSTables resolving duplicate keys by recency and reclaiming tombstones safely on bottommost compaction.

## Write Path

1. Caller invokes `KVStore::put(key, value)` or `KVStore::remove(key)`.
2. `write_mutex_` serializes mutation ordering and assigns a monotonic `sequence`.
3. The mutation record is appended to the active WAL segment (`wal_XXXXXX.log`) according to `Config::wal_sync_mode`.
4. Under `state_mutex_` (unique lock), the entry (or tombstone) is inserted into `active_memtable_`.
5. If `active_memtable_->approximateSizeBytes() >= Config::memtable_flush_threshold_bytes`, `maybeFlush()` rotates the WAL and promotes `active_memtable_` to `immutable_memtable_`, then writes a new SSTable + Bloom filter, commits `MANIFEST` atomically, and deletes superseded WAL segments.
6. If `sstables_.size() >= Config::compaction_sstable_threshold`, `compactInternal()` merges existing SSTables into a single compacted SSTable.

## Read Path (`get`)

1. Acquire `state_mutex_` (shared lock) and check `active_memtable_`, then `immutable_memtable_`.
   - If found and `is_tombstone == true`, return `std::nullopt`.
   - If found and live, return the value immediately.
2. Snapshot the `std::vector<std::shared_ptr<SSTableReader>>` and release `state_mutex_`.
3. Scan SSTables from newest to oldest:
   - If Bloom filters are enabled and `!bloom_filter.mayContain(key)`, skip disk access.
   - Check `[min_key, max_key]` bounds.
   - Binary-search the in-memory sparse index to locate the bounded block `[window_start, window_end)`.
   - Read that block sequentially from disk, verify per-record CRC32 (if enabled), and return if matched (hiding tombstones as `std::nullopt`).

## Range Scan (`rangeScan`)

`rangeScan(start_key, end_key)` operates over **inclusive** bounds `[start_key, end_key]`:
1. Collects range slices from `active_memtable_` and `immutable_memtable_` (if present) and opens streaming `SSTableReader::Iterator` cursors positioned at `start_key` for every SSTable whose `[min_key, max_key]` overlaps `[start_key, end_key]`.
2. Runs a k-way min-heap merge ordered by `(key ascending, recency descending)`.
3. Emits only the newest non-tombstone version for each distinct key.
