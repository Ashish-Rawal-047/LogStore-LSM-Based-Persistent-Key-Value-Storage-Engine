# LSM-Lite

### A Persistent LSM-Tree Based Embedded Key-Value Storage Engine

LSM-Lite is a lightweight embedded key-value storage engine built from scratch in C++. It implements the core architecture behind modern LSM-tree databases: **Write-Ahead Logging (WAL), an in-memory MemTable, immutable SSTables, Bloom filters, and background compaction**.

The project is designed to explore how write-optimized storage engines achieve high write throughput while managing the resulting read amplification and write amplification.

Rather than attempting to reproduce a production database such as RocksDB, LSM-Lite focuses on implementing the fundamental storage-engine mechanisms cleanly and measuring their performance experimentally.

---

## Features

* Persistent key-value storage
* `PUT`, `GET`, and `DELETE` operations
* Write-Ahead Log (WAL)
* Crash recovery through WAL replay
* In-memory MemTable
* Immutable Sorted String Tables (SSTables)
* Size-triggered SSTable compaction
* Tombstone-based deletion
* Bloom-filter-assisted lookups
* Sorted range scans
* Simple SSTable metadata/manifest
* Thread-safe write path
* Benchmarking framework
* p50/p95/p99 read-latency measurement
* Read amplification measurement
* Write amplification measurement

---

# Architecture

LSM-Lite follows the standard LSM-tree write path:

```text
                         Client
                           |
                           v
                  +------------------+
                  |    KVStore API   |
                  | get/put/delete   |
                  |   range-scan     |
                  +--------+---------+
                           |
                 +---------+---------+
                 |                   |
               WRITE               READ
                 |                   |
                 v                   v
             +-------+         +-----------+
             |  WAL  |         | MemTable  |
             +---+---+         +-----+-----+
                 |                    |
                 v                    | miss
             +----------+             v
             | MemTable |       +-------------+
             | std::map |       | Bloom Filter|
             +----+-----+       +------+------+ 
                  |                     |
             size threshold             v
                  |               +-----------+
                  v               |  SSTables |
             +----------+         +-----------+
             | SSTable  |
             +----+-----+
                  |
                  v
             +----------+
             |Compaction|
             +----+-----+
                  |
                  v
            Merged SSTable
```

---

# 1. Write-Ahead Log

Every mutation is first appended to the WAL before the in-memory state is updated.

```text
PUT alice 100
PUT bob   200
DELETE alice
```

Conceptually:

```text
Client
  |
  v
WAL append
  |
  v
MemTable update
```

This ensures that committed operations can be reconstructed after a process crash.

The WAL supports:

* sequential append
* record encoding
* checksums
* flushing/synchronization
* sequential replay
* recovery of the MemTable

---

# 2. MemTable

The MemTable stores recent writes in memory.

The initial implementation uses:

```cpp
std::map<std::string, Value>
```

This provides:

* ordered keys
* logarithmic lookup
* logarithmic insertion
* efficient iteration
* natural support for range scans

The choice of `std::map` intentionally keeps the implementation focused on the **storage-engine architecture** rather than spending significant development time implementing a custom concurrent skip list.

A skip-list MemTable can be implemented later as an extension.

---

# 3. MemTable Flush

The MemTable has a configurable size threshold.

When the threshold is reached:

```text
MemTable
    |
    v
Sort / iterate
    |
    v
SSTable
    |
    v
Persist to disk
```

The MemTable is then cleared and reused for new writes.

Because SSTables are immutable after creation, they can be safely read while other SSTables are being generated or compacted.

---

# 4. SSTables

An SSTable (Sorted String Table) is an immutable sorted file containing key-value records.

Example:

```text
apple       -> 10
banana      -> 20
cat         -> 30
dog         -> 40
elephant    -> 50
```

A simplified record layout is used:

```text
+-----------+-------------+-----------+-------------+
| Key Size  | Value Size  |    Key    |    Value    |
+-----------+-------------+-----------+-------------+
```

Keys are stored in sorted order.

This enables:

* efficient lookups
* sequential reads
* range scans
* merge-based compaction

---

# 5. GET Path

A lookup checks the newest data first.

```text
GET(key)
   |
   v
MemTable
   |
   | miss
   v
Bloom Filter
   |
   | maybe present
   v
SSTable
   |
   v
Result
```

Multiple SSTables are searched from newest to oldest.

This ordering is important because the same key can exist in multiple SSTables.

For example:

```text
Old SSTable:
A -> 10

New SSTable:
A -> 20
```

The correct result is:

```text
A -> 20
```

---

# 6. Deletes and Tombstones

LSM-tree databases cannot simply remove a key from every SSTable when `DELETE` is called.

Instead, LSM-Lite writes a tombstone:

```text
A -> TOMBSTONE
```

The tombstone hides older versions of the key.

During compaction, obsolete versions can be removed.

Example:

```text
SSTable 1:
A -> 10

SSTable 2:
A -> TOMBSTONE
```

After compaction:

```text
A -> TOMBSTONE
```

The database therefore correctly reports:

```text
GET(A) -> NOT_FOUND
```

---

# 7. Bloom Filters

Each SSTable can have an associated Bloom filter.

The Bloom filter quickly determines whether a key **cannot** exist in the SSTable.

```text
                 GET(key)
                    |
                    v
              Bloom Filter
               /        \
              /          \
       Definitely        Maybe
        absent           present
          |                |
          v                v
       Skip disk       Search SSTable
```

Bloom filters may produce false positives but never false negatives.

This makes them particularly useful for workloads containing many nonexistent-key lookups.

LSM-Lite benchmarks lookup performance with Bloom filters enabled and disabled.

---

# 8. Compaction

As new SSTables are generated, the number of files increases.

Without compaction:

```text
SSTable 1
SSTable 2
SSTable 3
SSTable 4
SSTable 5
...
```

A read may need to inspect many files.

LSM-Lite uses simple **size-triggered compaction**.

For example:

```text
4 SSTables
    |
    v
Merge
    |
    v
1 SSTable
```

The compaction algorithm performs a sorted merge of the input SSTables.

During compaction:

* newer values replace older values
* obsolete versions are removed
* tombstones are preserved when necessary
* a new sorted SSTable is generated
* obsolete SSTables can then be removed

Example:

```text
SSTable 1:

A -> 10
C -> 30
E -> 50


SSTable 2:

A -> 20
B -> 25
D -> 40
```

After compaction:

```text
A -> 20
B -> 25
C -> 30
D -> 40
E -> 50
```

---

# 9. Crash Recovery

Crash recovery is a core requirement of LSM-Lite.

Consider:

```text
PUT A 100
PUT B 200
PUT C 300
        |
        X
   Process Crash
```

On restart:

```text
WAL
 |
 v
Replay records
 |
 v
Reconstruct MemTable
 |
 v
Database state restored
```

The recovery procedure:

1. Open the WAL.
2. Read records sequentially.
3. Validate records.
4. Replay valid operations.
5. Reconstruct the MemTable.
6. Resume normal operation.

The project includes a crash-recovery test that deliberately terminates the process during writes and verifies that the WAL contents are recovered after restart.

---

# 10. Range Scan

Because both the MemTable and SSTables maintain sorted keys, LSM-Lite supports range queries.

Example:

```text
rangeScan("apple", "mango")
```

returns keys in sorted order:

```text
apple
banana
cat
dog
...
mango
```

A future optimization can merge iterators from multiple SSTables instead of materializing complete datasets in memory.

---

# 11. Concurrency

The initial implementation intentionally uses a simple synchronization model.

Writes are protected by a mutex:

```text
PUT
 |
 +--> lock
 |
 +--> WAL
 |
 +--> MemTable
 |
 +--> unlock
```

SSTables are immutable, so their contents do not change after creation.

This makes concurrent reads comparatively straightforward.

The project does **not** attempt lock-free data structures or highly concurrent production-grade scheduling.

Those are treated as future extensions.

---

# 12. Metadata

A lightweight metadata/manifest file tracks SSTables belonging to the database.

Example:

```text
manifest

sstable_001
sstable_002
sstable_005
```

After compaction:

```text
Before:

sstable_001
sstable_002
sstable_003
sstable_004


After:

sstable_005
```

The metadata allows the database to determine which SSTables should be loaded during startup.

---

# 13. Performance Evaluation

A major goal of the project is to **measure storage-engine behavior**, rather than simply implementing features.

The benchmark suite evaluates:

### Write Throughput

Measured in:

```text
operations / second
```

Across increasing dataset sizes.

### Read Latency

Measured using:

```text
p50
p95
p99
```

latency statistics.

### Bloom Filter Impact

Compare:

```text
Bloom Filter OFF
vs.
Bloom Filter ON
```

especially for negative lookups.

### Compaction Impact

Compare:

```text
Before Compaction
vs.
After Compaction
```

using:

* number of SSTables
* read latency
* read amplification

### Write Amplification

Write amplification is estimated as:

```text
Physical Bytes Written
----------------------
Logical Bytes Written
```

For example:

```text
Logical writes:   100 MB
Physical writes:  250 MB

Write amplification = 2.5x
```

This demonstrates the fundamental cost of LSM-tree compaction.

---

# 14. Benchmark Workloads

## Sequential Writes

```text
PUT key000001 value
PUT key000002 value
PUT key000003 value
...
```

Measures maximum write throughput.

## Random Reads

```text
GET random_key
```

Measures lookup latency.

## Negative Lookups

```text
GET nonexistent_key
```

Used to evaluate Bloom filter effectiveness.

## Mixed Workload

Example:

```text
70% PUT
20% GET
10% DELETE
```

Used to approximate a more realistic workload.

## Dataset Scaling

Benchmarks can be performed at:

```text
100K
500K
1M
5M
```

operations, depending on available hardware.

---

# 15. Example Results

Actual benchmark numbers should be generated on the target machine rather than hard-coded into the project.

The final README can contain results in this format:

| Dataset | Write Ops/s | p50 GET | p99 GET |
| ------: | ----------: | ------: | ------: |
|    100K |         TBD |     TBD |     TBD |
|    500K |         TBD |     TBD |     TBD |
|      1M |         TBD |     TBD |     TBD |
|      5M |         TBD |     TBD |     TBD |

Bloom filter comparison:

| Configuration    | p99 GET | Disk Reads |
| ---------------- | ------: | ---------: |
| Bloom Filter OFF |     TBD |        TBD |
| Bloom Filter ON  |     TBD |        TBD |

Compaction comparison:

| Metric             | Before | After |
| ------------------ | -----: | ----: |
| SSTables           |    TBD |   TBD |
| Read amplification |    TBD |   TBD |
| p99 latency        |    TBD |   TBD |

These values should be filled with measurements produced by the benchmark suite.

---

# 16. Why LSM-Trees?

LSM-trees are particularly attractive for write-heavy workloads.

Instead of constantly performing random updates to disk, writes follow a mostly sequential path:

```text
WAL
 ↓
MemTable
 ↓
SSTable
```

This can provide high write throughput.

The trade-off is that data must periodically be reorganized through compaction.

Therefore, an LSM-tree trades:

```text
Higher write efficiency
        for
Compaction overhead
```

and introduces three important performance considerations:

* **Write amplification**
* **Read amplification**
* **Space amplification**

---

# 17. LSM vs B-Tree

### LSM-Tree

Advantages:

* high write throughput
* sequential disk writes
* efficient batching
* good write-heavy performance

Costs:

* compaction
* read amplification
* write amplification
* additional storage management

### B-Tree

Advantages:

* efficient point lookups
* predictable read performance
* mature indexing architecture
* lower read amplification

Costs:

* random page updates
* potentially higher write cost for write-heavy workloads

The correct choice depends on workload characteristics.

LSM-trees are particularly attractive when sustained write throughput is important.

---

# 18. Why Simple Compaction?

LSM-Lite deliberately implements size-triggered compaction instead of a complete RocksDB-style leveled compaction engine.

The basic approach is:

```text
SSTable 1 ──┐
SSTable 2 ──┤
SSTable 3 ──┼──> Merge ──> SSTable N
SSTable 4 ──┘
```

This keeps the implementation manageable while still exposing the central LSM-tree trade-off.

In a production system, this could be extended to:

### Size-Tiered Compaction

Lower write amplification but potentially higher read amplification.

### Leveled Compaction

Lower read amplification but potentially higher write amplification.

The project therefore provides a foundation for discussing the same design decisions used by production storage engines.

---

# 19. Project Structure

```text
lsm-lite/
│
├── include/
│   ├── kvstore.h
│   ├── wal.h
│   ├── memtable.h
│   ├── sstable.h
│   ├── bloom_filter.h
│   ├── compaction.h
│   └── manifest.h
│
├── src/
│   ├── kvstore.cpp
│   ├── wal.cpp
│   ├── memtable.cpp
│   ├── sstable.cpp
│   ├── bloom_filter.cpp
│   ├── compaction.cpp
│   └── manifest.cpp
│
├── tests/
│   ├── wal_test.cpp
│   ├── memtable_test.cpp
│   ├── sstable_test.cpp
│   ├── compaction_test.cpp
│   └── recovery_test.cpp
│
├── benchmarks/
│   └── benchmark.cpp
│
├── data/
│
├── CMakeLists.txt
└── README.md
```

---

# 20. Build

```bash
git clone <repository-url>
cd lsm-lite

mkdir build
cd build

cmake ..
cmake --build .
```

---

# 21. Example Usage

```cpp
KVStore db("./data");

db.put("alice", "100");
db.put("bob", "200");

auto value = db.get("alice");

if (value) {
    std::cout << *value << std::endl;
}

db.remove("alice");

auto result = db.get("alice");
// NOT_FOUND
```

Range scan:

```cpp
auto results = db.rangeScan("a", "z");

for (const auto& [key, value] : results) {
    std::cout << key << " -> " << value << std::endl;
}
```

---

# 22. Testing

The test suite covers:

* basic PUT/GET
* overwrites
* DELETE
* tombstones
* range scans
* MemTable flushing
* SSTable persistence
* Bloom filter correctness
* compaction
* duplicate-version resolution
* WAL replay
* crash recovery

The most important integration test is:

```text
Write
  ↓
Kill Process
  ↓
Restart
  ↓
Replay WAL
  ↓
Verify Data
```

---

# 23. Design Trade-offs

LSM-Lite intentionally makes several engineering trade-offs.

| Decision                  | Reason                                     |
| ------------------------- | ------------------------------------------ |
| `std::map` MemTable       | Reduce implementation complexity           |
| Simple SSTable format     | Focus on storage-engine fundamentals       |
| Size-triggered compaction | Easier to reason about                     |
| Simple manifest           | Avoid production-grade metadata complexity |
| Mutex-based writes        | Straightforward correctness                |
| Bloom filters             | Demonstrate read optimization              |
| WAL replay                | Demonstrate durability                     |
| Benchmarking              | Quantify system behavior                   |

The project prioritizes **correctness, observability, and understanding of storage-engine internals** over production-level feature completeness.

---

# 24. Future Extensions

Possible extensions include:

* Custom skip-list MemTable
* LRU block cache
* Block-based SSTable indexes
* Leveled compaction
* Parallel compaction
* MVCC
* Snapshot reads
* Lock-free MemTable
* Distributed sharding
* Replication
* Remote storage
* Compression
* Prefix Bloom filters
* Transaction support

These are intentionally outside the core LSM-Lite implementation.

---

# 25. Key System Design Questions

This project is designed to support discussion of several database/system-design questions:

### Why use an LSM-tree instead of a B-tree?

Because LSM-trees can provide excellent write throughput by converting many random writes into sequential writes and batching them through MemTables and SSTables.

### Why does compaction exist?

Because without compaction, the number of SSTables grows and reads must search more files.

### Why does compaction create write amplification?

Because existing data may be rewritten into new SSTables multiple times.

### Why use Bloom filters?

To avoid unnecessary SSTable reads for keys that definitely do not exist.

### How does crash recovery work?

The WAL contains durable mutation records that can be replayed after a process crash.

### How would you scale the system?

Partition the keyspace across multiple LSM instances using hashing or range partitioning, then add replication for fault tolerance.

### How would you add MVCC?

Store multiple versions of each key with sequence numbers/timestamps and let readers select the newest version visible to their snapshot.

---

# 26. Learning Objectives

By building LSM-Lite, the project explores:

* storage-engine architecture
* persistent data structures
* WAL-based durability
* sorted storage
* SSTable design
* Bloom filters
* merge-sort algorithms
* compaction
* crash recovery
* read/write amplification
* latency benchmarking
* concurrency
* database design trade-offs

The emphasis is on understanding **why** the system is designed this way, not just implementing individual components.

---

# License

This project is intended for educational and experimental purposes.
