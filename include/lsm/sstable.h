#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "lsm/bloom_filter.h"
#include "lsm/types.h"

namespace lsm {

struct SSTableBuildResult {
    SSTableMetadata metadata;
    std::uint64_t bloom_bytes_written = 0;
};

// Streaming writer for immutable sorted SSTables + companion Bloom filter.
class SSTableBuilder {
public:
    static constexpr std::uint32_t kMagic = 0x4C535354;  // "LSST"
    static constexpr std::uint32_t kVersion = 1;
    static constexpr std::size_t kHeaderSize = 16;
    static constexpr std::size_t kRecordHeaderSize = 21;
    static constexpr std::size_t kFooterSize = 48;

    SSTableBuilder(const std::filesystem::path& sst_path,
                   const std::filesystem::path& bloom_path,
                   std::uint64_t sstable_id,
                   std::size_t expected_elements,
                   double bloom_fp_rate,
                   std::size_t index_interval = 16);
    ~SSTableBuilder();

    SSTableBuilder(const SSTableBuilder&) = delete;
    SSTableBuilder& operator=(const SSTableBuilder&) = delete;

    // Appends a record. Keys must be added in strictly ascending order.
    void add(const std::string& key, const ValueEntry& entry);

    // Finalizes index, footer, Bloom filter, syncs to disk, and atomically commits files.
    SSTableBuildResult finish();

    // Aborts building and removes temporary files.
    void abort();

    std::uint64_t recordCount() const { return record_count_; }

private:
    struct SparseIndexEntry {
        std::string key;
        std::uint64_t offset = 0;
    };

    void writeBuffered(const std::uint8_t* data, std::size_t length);
    void flushWriteBuffer();

    std::filesystem::path sst_path_;
    std::filesystem::path sst_tmp_path_;
    std::filesystem::path bloom_path_;
    std::uint64_t sstable_id_ = 0;
    std::size_t index_interval_ = 16;

    int fd_ = -1;
    std::vector<std::uint8_t> write_buffer_;
    static constexpr std::size_t kBufferCapacity = 64 * 1024;

    std::uint64_t current_offset_ = 0;
    std::uint64_t record_count_ = 0;
    std::uint64_t max_sequence_ = 0;
    bool has_last_key_ = false;
    std::string last_key_;

    std::vector<SparseIndexEntry> sparse_index_;
    BloomFilter bloom_filter_;
    bool finished_ = false;
};

class SSTableReader {
public:
    class Iterator {
    public:
        Iterator(const std::filesystem::path& path,
                 std::uint64_t start_offset,
                 std::uint64_t data_end_offset,
                 bool verify_checksums,
                 std::size_t max_payload_bytes,
                 AtomicEngineMetrics* metrics);

        bool valid() const { return valid_; }
        const std::string& key() const { return current_key_; }
        const ValueEntry& value() const { return current_entry_; }
        void next();

    private:
        void readNextRecord();

        std::ifstream stream_;
        std::uint64_t current_offset_ = 0;
        std::uint64_t data_end_offset_ = 0;
        bool verify_checksums_ = true;
        std::size_t max_payload_bytes_ = 64 * 1024 * 1024;
        AtomicEngineMetrics* metrics_ = nullptr;
        bool valid_ = false;
        std::string current_key_;
        ValueEntry current_entry_;
    };

    ~SSTableReader();

    SSTableReader(const SSTableReader&) = delete;
    SSTableReader& operator=(const SSTableReader&) = delete;

    static std::shared_ptr<SSTableReader> open(const std::filesystem::path& sst_path,
                                               const std::filesystem::path& bloom_path,
                                               std::uint64_t id,
                                               bool verify_checksums = true,
                                               std::size_t max_payload_bytes = 64 * 1024 * 1024);

    // Point lookup. Checks Bloom filter first if use_bloom is true.
    std::optional<ValueEntry> get(const std::string& key,
                                  bool use_bloom,
                                  bool verify_checksums,
                                  AtomicEngineMetrics* metrics = nullptr) const;

    // Sequential streaming iterator starting at start_key (if provided) or beginning.
    std::unique_ptr<Iterator> newIterator(const std::string* start_key = nullptr,
                                          AtomicEngineMetrics* metrics = nullptr) const;

    // Range scan over [start_key, end_key] (inclusive).
    std::vector<std::pair<std::string, ValueEntry>> rangeScan(
        const std::string& start_key,
        const std::string& end_key,
        AtomicEngineMetrics* metrics = nullptr) const;

    // Marks the underlying SSTable and Bloom files to be unlinked when the last
    // shared_ptr<SSTableReader> is destroyed.
    void markObsoleteForDeletion();

    std::uint64_t id() const { return id_; }
    std::uint64_t recordCount() const { return record_count_; }
    std::uint64_t fileSizeBytes() const { return file_size_; }
    std::uint64_t maxSequence() const { return max_sequence_; }
    const std::filesystem::path& path() const { return sst_path_; }
    const std::filesystem::path& bloomPath() const { return bloom_path_; }
    bool hasBloomFilter() const { return bloom_filter_.has_value(); }
    const std::string& minKey() const { return min_key_; }
    const std::string& maxKey() const { return max_key_; }

    SSTableMetadata metadata() const {
        return SSTableMetadata{id_, record_count_, file_size_, max_sequence_,
                               sst_path_.filename().string()};
    }

private:
    struct SparseIndexEntry {
        std::string key;
        std::uint64_t offset = 0;
    };

    SSTableReader() = default;
    std::size_t findIndexSlot(const std::string& key) const;

    std::uint64_t id_ = 0;
    std::filesystem::path sst_path_;
    std::filesystem::path bloom_path_;
    std::uint64_t file_size_ = 0;
    std::uint64_t index_offset_ = 0;
    std::uint64_t record_count_ = 0;
    std::uint64_t max_sequence_ = 0;
    bool verify_checksums_ = true;
    std::size_t max_payload_bytes_ = 64 * 1024 * 1024;

    std::vector<SparseIndexEntry> sparse_index_;
    std::string min_key_;
    std::string max_key_;
    std::optional<BloomFilter> bloom_filter_;

    mutable std::mutex io_mutex_;
    mutable std::ifstream read_stream_;
    std::atomic<bool> obsolete_{false};
};

}  // namespace lsm
