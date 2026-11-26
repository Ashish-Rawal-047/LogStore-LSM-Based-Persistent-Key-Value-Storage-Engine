# LSM

### A Persistent LSM-Tree Based Embedded Key-Value Storage Engine

LSM-Lite is a complete, persistent embedded key-value storage engine built from scratch in modern C++17. It implements the core architecture behind production LSM-tree storage engines: **checksummed Write-Ahead Logging (WAL), an ordered `std::map` MemTable, immutable Sorted String Tables (SSTables) with sparse indexes, companion Bloom filters, tombstone deletion, atomic Manifest management, size-triggered compaction, crash recovery, and an instrumented benchmarking suite**.

---

## Features

* **Embedded KVStore API**: `put`, `get`, `remove`, `rangeScan` (inclusive `[start, end]`), `flush`, `compact`, and `close`
* **Write-Ahead Log (WAL)**: Binary sequential log with CRC32 per-record checksums, configurable durability (`kSync`, `kFlush`, `kNone`), tail-truncation recovery, and strict corruption detection
* **MemTable**: Ordered `std::map<std::string, ValueEntry>` with approximate memory-footprint tracking and configurable flush threshold
* **Immutable SSTables**: Binary format with 16-byte header, sorted CRC32-protected records, in-memory sparse index, min/max bounds, and 48-byte checksummed footer
* **Bloom Filters**: Double-hashed bit arrays with configurable false-positive rate, persisted in companion `.bloom` files
* **Tombstone Semantics**: Logical deletions via tombstones that shadow older SSTables and are safely reclaimed on bottommost compaction
* **Size-Triggered Compaction**: K-way min-heap sorted merge resolving duplicate keys by recency with atomic Manifest replacement
* **Crash Recovery**: Startup recovery replays WAL segments `>= min_wal_id`, cleans interrupted `.tmp` and orphan files, and restores MemTable state
* **Thread-Safe Concurrency**: `std::shared_mutex` for concurrent readers, serialized writers/flush/compaction with strict deadlock-free lock ordering, and `std::shared_ptr`-safe obsolete SSTable cleanup
* **Observability & Benchmarking**: Built-in byte/probe instrumentation for throughput, p50/p95/p99 latency, Bloom filter impact, compaction impact, read amplification, and write amplification

---

## Architecture

```text
                         Client
                           |
                           v
                  +------------------+
                  |    KVStore API   |
                  | put/get/remove   |
                  | rangeScan/flush  |
                  +--------+---------+
                           |
                 +---------+---------+
                 |                   |
               WRITE               READ
                 |                   |
                 v                   v
             +-------+         +------------------+
             |  WAL  |         | Active MemTable  |
             +---+---+         +--------+---------+
                 |                      | miss
                 v                      v
             +----------+      +------------------+
             | MemTable |      | Immutable MemTbl |
             | std::map |      +--------+---------+
             +----+-----+               | miss
                  |                     v
             size threshold    +------------------+
                  |            |   Bloom Filter   |
                  v            +--------+---------+
             +----------+               | maybe present
             | SSTable  |               v
             | (.sst)   |      +------------------+
             +----+-----+      | Sparse Index +   |
                  |            | SSTables (new->  |
                  v            | old) on disk     |
             +----------+      +------------------+
             |Compaction|
             | (k-way   |
             |  merge)  |
             +----+-----+
                  |
                  v
            Merged SSTable + Atomic MANIFEST
```

---

## Write & Read Paths

### Write Path (`put` / `remove`)
1. Acquire `write_mutex_` and assign a monotonic sequence number.
2. Serialize and append the `PUT` or `DELETE` record (with CRC32) to the active WAL segment (`wal_XXXXXX.log`).
3. Under `state_mutex_`, insert the entry (or tombstone) into `active_memtable_`.
4. If `active_memtable_->approximateSizeBytes() >= memtable_flush_threshold_bytes`, rotate the WAL, promote `active_memtable_` to `immutable_memtable_`, write a new SSTable + `.bloom`, atomically update `MANIFEST`, and remove superseded WAL segments.
5. Trigger `compact()` if `sstables_.size() >= compaction_sstable_threshold`.

### Read Path (`get`)
1. Under a shared lock on `state_mutex_`, check `active_memtable_` then `immutable_memtable_`.
2. Search SSTables from **newest to oldest**:
   - Consult the companion Bloom filter (when enabled) to skip disk reads for absent keys.
   - Check `[min_key, max_key]` bounds.
   - Binary-search the sparse index to read only the bounded record block (`<= 16` records) from disk and verify its CRC32 checksum.
3. Return `std::nullopt` if a tombstone is encountered or no entry exists.

### Range Scan (`rangeScan(startKey, endKey)`)
* Bounds are **inclusive** on both ends (`[startKey, endKey]`).
* Performs a k-way min-heap merge across `active_memtable_`, `immutable_memtable_`, and overlapping SSTable streaming iterators.
* Resolves duplicate keys to the newest version and omits tombstoned keys.

---

## Component Details

* **WAL Implementation** (`src/wal.cpp`): 16-byte segment header (`"LWAL"`, version, segment ID) + 21-byte record headers (`CRC32 | SeqNum | OpType | KeyLen | ValLen`) + payload. Supports `SyncMode::kSync` (`fsync`/`FlushFileBuffers`), `SyncMode::kFlush` (direct OS write), and `SyncMode::kNone` (64 KiB buffered).
* **MemTable** (`src/memtable.cpp`): `std::map<std::string, ValueEntry>` tracking approximate byte usage (keys, values, entry structs, and `std::map` node overhead).
* **SSTable Binary Format** (`src/sstable.cpp`): 16-byte file header (`"LSST"`) -> sorted CRC32-checksummed data records -> sparse key-offset index + `max_key` -> 48-byte footer with `MetaCRC32`. See [BINARY_FORMAT.md](docs/BINARY_FORMAT.md).
* **Bloom Filter** (`src/bloom_filter.cpp`): Optimal bit-array sizing $m = \lceil -n \ln p / (\ln 2)^2 \rceil$ and double hashing ($h_1 + i \cdot h_2 \pmod m$), serialized with CRC32 validation in `.bloom` files.
* **Flush & Compaction** (`src/kvstore.cpp`, `src/compaction.cpp`): WAL rotation precedes SSTable persistence so crash recovery never loses in-flight writes. Compaction performs a streaming k-way merge across SSTables and drops tombstones when no older SSTables exist below the compacted set.
* **Crash Recovery** (`src/kvstore.cpp`, `src/manifest.cpp`): Validates `MANIFEST` CRC32, cleans stale `*.tmp` and unregistered files, loads SSTables, and replays WAL segments `>= min_wal_id` while safely truncating incomplete tail writes and rejecting mid-file CRC corruption. See [CRASH_RECOVERY.md](docs/CRASH_RECOVERY.md).
* **Concurrency Model**: Strict lock order `flush_mutex_ -> compaction_mutex_ -> write_mutex_ -> manifest_mutex_ -> state_mutex_`. Concurrent readers hold `std::shared_lock<std::shared_mutex>` only briefly to check MemTables and snapshot `std::shared_ptr<SSTableReader>` handles; obsolete SSTables are unlinked only when their last reader drops its reference.

---

## Project Structure

```text
.
├── include/lsm/
│   ├── bloom_filter.h
│   ├── compaction.h
│   ├── config.h
│   ├── kvstore.h
│   ├── manifest.h
│   ├── memtable.h
│   ├── sstable.h
│   ├── types.h
│   ├── utilities.h
│   └── wal.h
├── src/
│   ├── bloom_filter.cpp
│   ├── compaction.cpp
│   ├── kvstore.cpp
│   ├── manifest.cpp
│   ├── memtable.cpp
│   ├── sstable.cpp
│   ├── utilities.cpp
│   └── wal.cpp
├── tests/
│   ├── test_framework.h
│   ├── wal_test.cpp
│   ├── memtable_test.cpp
│   ├── bloom_filter_test.cpp
│   ├── sstable_test.cpp
│   ├── compaction_test.cpp
│   ├── recovery_test.cpp
│   ├── crash_worker.cpp
│   ├── concurrency_test.cpp
│   └── integration_test.cpp
├── benchmarks/
│   ├── benchmark_utils.h
│   └── benchmark.cpp
├── examples/
│   └── basic_usage.cpp
├── docs/
│   ├── ARCHITECTURE.md
│   ├── BINARY_FORMAT.md
│   ├── CRASH_RECOVERY.md
│   └── DESIGN_DECISIONS.md
├── data/
│   └── .gitkeep
├── CMakeLists.txt
├── LICENSE
└── readme.md
```

---

## Build Instructions

Requires CMake 3.16+ and a C++17 compiler (GCC, Clang, or MSVC).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

---

## Example Usage

```cpp
#include "lsm/kvstore.h"
#include <iostream>

int main() {
    lsm::KVStore db("./data");

    db.put("alice", "100");
    db.put("bob", "200");

    if (auto value = db.get("alice")) {
        std::cout << *value << "\n";
    }

    db.remove("alice");
    // db.get("alice") -> std::nullopt

    for (const auto& kv : db.rangeScan("a", "z")) {
        std::cout << kv.key << " -> " << kv.value << "\n";
    }

    db.flush();
    db.close();
}
```

Run the included example:

```bash
./build/basic_usage
```

---

## Testing Instructions

Run the complete test suite (8 test executables, 23 test cases, including real OS subprocess crash recovery via `TerminateProcess`/`SIGKILL`):

```bash
ctest --test-dir build --output-on-failure
```

Test suites covered:
* `wal_test` — serialization, PUT/DELETE replay, tail truncation, CRC corruption detection, sync modes
* `memtable_test` — inserts, overwrites, tombstones, sorted/range scans, memory tracking
* `bloom_filter_test` — zero false negatives, measured FP rate, CRC serialization, real KVStore disk-skip verification
* `sstable_test` — creation, point lookup, range scan, empty SSTable, record/footer corruption detection
* `compaction_test` — multi-SSTable merge, newest-wins duplicate resolution, tombstone preservation & bottommost reclamation
* `recovery_test` — subprocess hard-kill recovery, post-flush abort recovery, interrupted `MANIFEST.tmp`/orphan cleanup, corruption rejection
* `concurrency_test` — 4 concurrent writer threads + 4 concurrent reader threads with live flushes and auto-compaction
* `integration_test` — full lifecycle across restarts, deletes, range scans, and compaction

---

## Benchmark Instructions & Measured Results

Run the benchmark suite:

```bash
./build/lsm_benchmark --csv benchmark_results.csv
# Optional 5M scaling workload:
./build/lsm_benchmark --5m --csv benchmark_results.csv
```

### Actual Measured Results
*(Measured on Windows x86_64, MinGW-w64 GCC 13.2.0 `-O3` Release build, 64-byte values, 4 MiB MemTable, compaction threshold = 4, Bloom FP = 1%, WAL `SyncMode::kNone`; 20,000 GET samples per latency measurement.)*

#### Dataset Scaling (Sequential Writes + Random GETs)

| Dataset | Write Ops/s | p50 GET (us) | p95 GET (us) | p99 GET (us) | Write Amp | Final SSTables |
| ------: | ----------: | -----------: | -----------: | -----------: | --------: | -------------: |
|    100K |     283,792 |         6.20 |        13.40 |        21.40 |     4.02x |              1 |
|    500K |     179,190 |        11.00 |        24.70 |        45.10 |     7.47x |              2 |
|      1M |      85,833 |        11.30 |        24.40 |        44.00 |    11.23x |              3 |

#### Bloom Filter Impact (20,000 Negative Lookups across 66 SSTables)

| Configuration    | p50 GET (us) | p95 GET (us) | p99 GET (us) | SSTable Disk Lookups | Bloom Rejects |
| ---------------- | -----------: | -----------: | -----------: | -------------------: | ------------: |
| Bloom Filter OFF |         9.50 |        13.60 |        26.80 |               19,989 |             0 |
| Bloom Filter ON  |         5.40 |         6.60 |        18.60 |                  202 |     1,306,606 |

*Bloom filters eliminated **98.99%** of SSTable disk lookups on negative queries (matching the configured 1% false-positive rate).*

#### Compaction Impact (120K Overlapping Writes over 50K Distinct Keys, 20K Random GETs)

| Metric              | Before Compaction | After Compaction |
| ------------------- | ----------------: | ---------------: |
| SSTables            |                78 |                1 |
| SSTable Probes/GET  |             29.42 |             1.00 |
| Read Amp (Disk/GET) |             1.288 |            1.000 |
| p50 GET (us)        |              9.00 |             9.60 |
| p95 GET (us)        |             26.20 |            21.40 |
| p99 GET (us)        |             44.20 |            38.70 |

*(Compaction runtime: 173.3 ms)*

#### Mixed Workload (70% PUT / 20% GET / 10% DELETE, 100K Ops)

* **Throughput**: `207,324 ops/sec`
* **GET Latency**: `p50 = 0.80 us`, `p95 = 12.00 us`, `p99 = 21.90 us`
* **Write Amplification**: `3.06x` (`5,366,179` logical bytes vs `16,405,305` physical bytes written)

---

## Design Trade-offs & Limitations

* **Full-set compaction vs. leveled compaction**: Merging all SSTables on trigger keeps compaction simple and deterministic, but causes write amplification to grow with dataset size (`4.02x` at 100K -> `11.23x` at 1M).
* **Single `std::map` MemTable**: Clean and readable, though concurrent writers serialize on `write_mutex_`.
* **No block cache or compression**: Point lookups read sparse-indexed blocks (`<= 16` records) directly via OS file cache without an in-process LRU block cache or Snappy/LZ4 compression.
* **Single-process embedded engine**: File locking assumes one `KVStore` instance per database directory.

## Future Improvements

* Leveled or size-tiered compaction to bound write amplification on large datasets
* Lock-free skip-list MemTable and concurrent multi-threaded write batching
* In-memory LRU block cache and prefix compression / LZ4 block compression
* MVCC snapshot isolation (`Snapshot` reads pinned to sequence numbers)

---

## License

This project is licensed under the MIT License — see [LICENSE](LICENSE).
