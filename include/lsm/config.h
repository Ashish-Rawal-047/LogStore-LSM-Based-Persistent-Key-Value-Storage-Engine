#pragma once

#include <cstddef>

#include "lsm/types.h"

namespace lsm {

struct Config {
    // Approximate MemTable size in bytes before triggering a flush to SSTable.
    std::size_t memtable_flush_threshold_bytes = 4 * 1024 * 1024;  // 4 MiB

    // Number of SSTables at which size-triggered compaction runs.
    std::size_t compaction_sstable_threshold = 4;

    // Target false-positive rate for per-SSTable Bloom filters.
    double bloom_false_positive_rate = 0.01;

    // Toggle Bloom filter usage during point lookups (useful for benchmarking).
    bool enable_bloom_filters = true;

    // Durability mode for WAL appends.
    SyncMode wal_sync_mode = SyncMode::kSync;

    // Verify per-record CRC32 checksums on SSTable reads and scans.
    bool verify_checksums_on_read = true;

    // Automatically compact when SSTable count reaches compaction_sstable_threshold.
    bool enable_auto_compaction = true;

    // Number of data records between sparse index entries in SSTables.
    std::size_t sstable_index_interval = 16;

    // Reject records exceeding this bound during WAL/SSTable parsing to guard
    // against corrupted length prefixes causing OOM.
    std::size_t max_record_payload_bytes = 64 * 1024 * 1024;  // 64 MiB
};

}  // namespace lsm
