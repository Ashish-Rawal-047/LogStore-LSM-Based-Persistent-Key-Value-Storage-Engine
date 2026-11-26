#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace lsm {

enum class RecordType : std::uint8_t {
    kPut = 1,
    kDelete = 2
};

enum class SyncMode : std::uint8_t {
    kNone = 0,   // Buffered OS writes; synced on SSTable/Manifest persistence
    kFlush = 1,  // Write directly to OS kernel buffers (survives process kill)
    kSync = 2    // Write + fsync/FlushFileBuffers on every WAL append (survives power loss)
};

struct ValueEntry {
    std::string value;
    bool is_tombstone = false;
    std::uint64_t sequence = 0;
};

struct KeyValue {
    std::string key;
    std::string value;

    bool operator==(const KeyValue& other) const {
        return key == other.key && value == other.value;
    }
};

struct WALRecord {
    std::uint64_t sequence = 0;
    RecordType type = RecordType::kPut;
    std::string key;
    std::string value;
};

struct SSTableMetadata {
    std::uint64_t id = 0;
    std::uint64_t record_count = 0;
    std::uint64_t file_size_bytes = 0;
    std::uint64_t max_sequence = 0;
    std::string filename;
};

struct EngineStats {
    std::uint64_t logical_bytes_written = 0;
    std::uint64_t physical_bytes_written = 0;
    std::uint64_t wal_bytes_written = 0;
    std::uint64_t sstable_bytes_written = 0;
    std::uint64_t bloom_bytes_written = 0;
    std::uint64_t manifest_bytes_written = 0;

    std::uint64_t total_gets = 0;
    std::uint64_t memtable_hits = 0;
    std::uint64_t bloom_checks = 0;
    std::uint64_t bloom_rejects = 0;
    std::uint64_t sstable_disk_lookups = 0;
    std::uint64_t sstable_bytes_read = 0;

    std::uint64_t flushes_completed = 0;
    std::uint64_t compactions_completed = 0;
    std::size_t current_sstable_count = 0;
    std::size_t memtable_entries = 0;
    std::size_t memtable_bytes = 0;

    double writeAmplification() const {
        if (logical_bytes_written == 0) {
            return 0.0;
        }
        return static_cast<double>(physical_bytes_written) /
               static_cast<double>(logical_bytes_written);
    }

    double readAmplification() const {
        if (total_gets == 0) {
            return 0.0;
        }
        return static_cast<double>(sstable_disk_lookups) /
               static_cast<double>(total_gets);
    }
};

struct AtomicEngineMetrics {
    std::atomic<std::uint64_t> logical_bytes_written{0};
    std::atomic<std::uint64_t> wal_bytes_written{0};
    std::atomic<std::uint64_t> sstable_bytes_written{0};
    std::atomic<std::uint64_t> bloom_bytes_written{0};
    std::atomic<std::uint64_t> manifest_bytes_written{0};

    std::atomic<std::uint64_t> total_gets{0};
    std::atomic<std::uint64_t> memtable_hits{0};
    std::atomic<std::uint64_t> bloom_checks{0};
    std::atomic<std::uint64_t> bloom_rejects{0};
    std::atomic<std::uint64_t> sstable_disk_lookups{0};
    std::atomic<std::uint64_t> sstable_bytes_read{0};

    std::atomic<std::uint64_t> flushes_completed{0};
    std::atomic<std::uint64_t> compactions_completed{0};

    void resetReadCounters() {
        total_gets.store(0, std::memory_order_relaxed);
        memtable_hits.store(0, std::memory_order_relaxed);
        bloom_checks.store(0, std::memory_order_relaxed);
        bloom_rejects.store(0, std::memory_order_relaxed);
        sstable_disk_lookups.store(0, std::memory_order_relaxed);
        sstable_bytes_read.store(0, std::memory_order_relaxed);
    }

    EngineStats snapshot(std::size_t sstable_count,
                         std::size_t memtable_entries,
                         std::size_t memtable_bytes) const {
        EngineStats s;
        s.logical_bytes_written = logical_bytes_written.load(std::memory_order_relaxed);
        s.wal_bytes_written = wal_bytes_written.load(std::memory_order_relaxed);
        s.sstable_bytes_written = sstable_bytes_written.load(std::memory_order_relaxed);
        s.bloom_bytes_written = bloom_bytes_written.load(std::memory_order_relaxed);
        s.manifest_bytes_written = manifest_bytes_written.load(std::memory_order_relaxed);
        s.physical_bytes_written = s.wal_bytes_written + s.sstable_bytes_written +
                                   s.bloom_bytes_written + s.manifest_bytes_written;
        s.total_gets = total_gets.load(std::memory_order_relaxed);
        s.memtable_hits = memtable_hits.load(std::memory_order_relaxed);
        s.bloom_checks = bloom_checks.load(std::memory_order_relaxed);
        s.bloom_rejects = bloom_rejects.load(std::memory_order_relaxed);
        s.sstable_disk_lookups = sstable_disk_lookups.load(std::memory_order_relaxed);
        s.sstable_bytes_read = sstable_bytes_read.load(std::memory_order_relaxed);
        s.flushes_completed = flushes_completed.load(std::memory_order_relaxed);
        s.compactions_completed = compactions_completed.load(std::memory_order_relaxed);
        s.current_sstable_count = sstable_count;
        s.memtable_entries = memtable_entries;
        s.memtable_bytes = memtable_bytes;
        return s;
    }
};

}  // namespace lsm
