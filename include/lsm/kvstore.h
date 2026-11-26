#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

#include "lsm/config.h"
#include "lsm/manifest.h"
#include "lsm/memtable.h"
#include "lsm/sstable.h"
#include "lsm/types.h"
#include "lsm/wal.h"

namespace lsm {

class KVStore {
public:
    explicit KVStore(const std::filesystem::path& db_dir, Config config = Config{});
    ~KVStore();

    KVStore(const KVStore&) = delete;
    KVStore& operator=(const KVStore&) = delete;

    // Inserts or updates a key-value pair. Thread-safe.
    void put(const std::string& key, const std::string& value);

    // Point lookup returning the newest non-tombstone value, or std::nullopt.
    std::optional<std::string> get(const std::string& key) const;

    // Logically deletes a key by appending a tombstone. Thread-safe.
    void remove(const std::string& key);

    // Returns sorted key-value pairs in the inclusive range [start_key, end_key].
    // Tombstoned keys are omitted and duplicate keys resolve to the newest version.
    std::vector<KeyValue> rangeScan(const std::string& start_key,
                                    const std::string& end_key) const;

    // Persists the current active MemTable to a new SSTable and rotates the WAL.
    void flush();

    // Compacts existing SSTables into a single merged SSTable.
    void compact();

    // Safely flushes WAL buffers and closes open handles. Idempotent.
    void close();

    bool isOpen() const { return open_.load(std::memory_order_acquire); }

    // Toggles Bloom filter usage at runtime (useful for A/B read benchmarks).
    void setBloomFiltersEnabled(bool enabled) {
        enable_bloom_filters_.store(enabled, std::memory_order_release);
    }
    bool bloomFiltersEnabled() const {
        return enable_bloom_filters_.load(std::memory_order_acquire);
    }

    void resetReadStats() { metrics_.resetReadCounters(); }
    EngineStats stats() const;
    std::size_t sstableCount() const;
    const Config& config() const { return config_; }
    const std::filesystem::path& directory() const { return db_dir_; }

private:
    void openAndRecover();
    void cleanupStaleTempFiles() const;
    void cleanupOrphanFiles(const ManifestData& manifest) const;
    void deleteWalSegmentsBelow(std::uint64_t min_wal_id) const;

    void maybeFlush();
    void flushInternal(bool force);
    void compactInternal(bool force);

    std::filesystem::path db_dir_;
    Config config_;
    std::atomic<bool> open_{false};
    std::atomic<bool> enable_bloom_filters_{true};

    // Strict lock acquisition order:
    //   flush_mutex_ -> write_mutex_ -> state_mutex_
    //   flush_mutex_ -> manifest_mutex_ -> state_mutex_
    //   compaction_mutex_ -> manifest_mutex_ -> state_mutex_
    mutable std::shared_mutex state_mutex_;
    std::mutex write_mutex_;
    std::mutex flush_mutex_;
    std::mutex compaction_mutex_;
    std::mutex manifest_mutex_;

    std::unique_ptr<MemTable> active_memtable_;
    std::unique_ptr<MemTable> immutable_memtable_;
    std::vector<std::shared_ptr<SSTableReader>> sstables_;  // Ordered oldest -> newest

    WAL active_wal_;
    std::uint64_t next_wal_id_ = 1;
    std::uint64_t min_wal_id_ = 1;
    std::atomic<std::uint64_t> next_sstable_id_{1};
    std::atomic<std::uint64_t> next_sequence_{1};

    mutable AtomicEngineMetrics metrics_;
};

}  // namespace lsm
