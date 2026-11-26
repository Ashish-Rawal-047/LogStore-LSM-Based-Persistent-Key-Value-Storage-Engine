#include "lsm/kvstore.h"

#include <algorithm>
#include <queue>
#include <set>
#include <stdexcept>
#include <utility>

#include "lsm/compaction.h"
#include "lsm/utilities.h"

namespace lsm {

KVStore::KVStore(const std::filesystem::path& db_dir, Config config)
    : db_dir_(db_dir),
      config_(std::move(config)),
      enable_bloom_filters_(config_.enable_bloom_filters) {
    openAndRecover();
}

KVStore::~KVStore() {
    try {
        close();
    } catch (...) {
        // Destructors must never throw.
    }
}

void KVStore::cleanupStaleTempFiles() const {
    if (!std::filesystem::exists(db_dir_)) {
        return;
    }
    for (const auto& entry : std::filesystem::directory_iterator(db_dir_)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".tmp") == 0) {
            std::error_code ec;
            std::filesystem::remove(entry.path(), ec);
        }
    }
}

void KVStore::cleanupOrphanFiles(const ManifestData& manifest) const {
    std::set<std::string> valid_files;
    for (const auto& sst : manifest.sstables) {
        valid_files.insert(sst.filename);
        valid_files.insert(formatBloomFilename(sst.id));
    }

    for (const auto& entry : std::filesystem::directory_iterator(db_dir_)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        const bool is_sst = (name.rfind("sst_", 0) == 0) &&
                            ((name.size() > 4 && name.compare(name.size() - 4, 4, ".sst") == 0) ||
                             (name.size() > 6 && name.compare(name.size() - 6, 6, ".bloom") == 0));
        if (is_sst && valid_files.find(name) == valid_files.end()) {
            std::error_code ec;
            std::filesystem::remove(entry.path(), ec);
        }
    }
}

void KVStore::deleteWalSegmentsBelow(std::uint64_t min_wal_id) const {
    if (!std::filesystem::exists(db_dir_)) {
        return;
    }
    for (const auto& entry : std::filesystem::directory_iterator(db_dir_)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        std::uint64_t wal_id = 0;
        if (parseWALFilenameId(entry.path().filename().string(), wal_id) &&
            wal_id < min_wal_id) {
            std::error_code ec;
            std::filesystem::remove(entry.path(), ec);
        }
    }
}

void KVStore::openAndRecover() {
    std::filesystem::create_directories(db_dir_);
    cleanupStaleTempFiles();

    ManifestData manifest = Manifest::loadOrCreate(db_dir_);
    next_sstable_id_.store(std::max<std::uint64_t>(manifest.next_sstable_id, 1));
    min_wal_id_ = std::max<std::uint64_t>(manifest.min_wal_id, 1);

    // Load all SSTables registered in the manifest (ordered oldest -> newest).
    sstables_.clear();
    std::uint64_t max_seq = 0;
    for (const auto& meta : manifest.sstables) {
        const std::filesystem::path sst_path = db_dir_ / meta.filename;
        const std::filesystem::path bloom_path = db_dir_ / formatBloomFilename(meta.id);
        auto reader = SSTableReader::open(sst_path,
                                          bloom_path,
                                          meta.id,
                                          config_.verify_checksums_on_read,
                                          config_.max_record_payload_bytes);
        if (reader->maxSequence() > max_seq) {
            max_seq = reader->maxSequence();
        }
        sstables_.push_back(std::move(reader));
    }

    cleanupOrphanFiles(manifest);
    deleteWalSegmentsBelow(min_wal_id_);

    // Discover remaining WAL segments >= min_wal_id_ and replay them in ID order.
    std::vector<std::pair<std::uint64_t, std::filesystem::path>> wal_files;
    for (const auto& entry : std::filesystem::directory_iterator(db_dir_)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        std::uint64_t wal_id = 0;
        if (parseWALFilenameId(entry.path().filename().string(), wal_id) &&
            wal_id >= min_wal_id_) {
            wal_files.emplace_back(wal_id, entry.path());
        }
    }
    std::sort(wal_files.begin(), wal_files.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    active_memtable_ = std::make_unique<MemTable>();
    immutable_memtable_.reset();

    std::uint64_t last_wal_id = 0;
    std::uint64_t last_wal_valid_bytes = 0;
    std::filesystem::path last_wal_path;

    for (const auto& [wal_id, wal_path] : wal_files) {
        WALReplayResult replay = WAL::replay(wal_path,
                                             config_.max_record_payload_bytes,
                                             true /* truncate_corrupt_tail */);
        if (replay.corruption_detected) {
            throw std::runtime_error("WAL corruption detected in " + wal_path.string() +
                                     ": " + replay.error_message);
        }

        for (const auto& rec : replay.records) {
            if (rec.sequence > max_seq) {
                max_seq = rec.sequence;
            }
            if (rec.type == RecordType::kPut) {
                active_memtable_->put(rec.key, rec.value, rec.sequence);
            } else if (rec.type == RecordType::kDelete) {
                active_memtable_->remove(rec.key, rec.sequence);
            }
        }

        last_wal_id = wal_id;
        last_wal_valid_bytes = replay.valid_bytes;
        last_wal_path = wal_path;
    }

    next_sequence_.store(std::max<std::uint64_t>(manifest.next_sequence, max_seq + 1));

    if (last_wal_id > 0) {
        active_wal_.open(last_wal_path, last_wal_id, config_.wal_sync_mode, last_wal_valid_bytes);
        next_wal_id_ = last_wal_id + 1;
    } else {
        const std::uint64_t new_wal_id = min_wal_id_;
        const std::uint64_t hdr_bytes = active_wal_.open(
            db_dir_ / formatWALFilename(new_wal_id), new_wal_id, config_.wal_sync_mode);
        metrics_.wal_bytes_written.fetch_add(hdr_bytes, std::memory_order_relaxed);
        next_wal_id_ = new_wal_id + 1;
    }

    open_.store(true, std::memory_order_release);
}

void KVStore::put(const std::string& key, const std::string& value) {
    if (!open_.load(std::memory_order_acquire)) {
        throw std::runtime_error("KVStore is closed");
    }

    bool should_flush = false;
    {
        std::lock_guard<std::mutex> write_lock(write_mutex_);
        if (!open_.load(std::memory_order_acquire)) {
            throw std::runtime_error("KVStore is closed");
        }

        const std::uint64_t seq = next_sequence_.fetch_add(1, std::memory_order_relaxed);
        const std::uint64_t wal_bytes = active_wal_.append(
            WALRecord{seq, RecordType::kPut, key, value});

        metrics_.logical_bytes_written.fetch_add(key.size() + value.size(),
                                                 std::memory_order_relaxed);
        metrics_.wal_bytes_written.fetch_add(wal_bytes, std::memory_order_relaxed);

        {
            std::unique_lock<std::shared_mutex> state_lock(state_mutex_);
            active_memtable_->put(key, value, seq);
            should_flush = active_memtable_->approximateSizeBytes() >=
                           config_.memtable_flush_threshold_bytes;
        }
    }

    if (should_flush) {
        maybeFlush();
    }
}

void KVStore::remove(const std::string& key) {
    if (!open_.load(std::memory_order_acquire)) {
        throw std::runtime_error("KVStore is closed");
    }

    bool should_flush = false;
    {
        std::lock_guard<std::mutex> write_lock(write_mutex_);
        if (!open_.load(std::memory_order_acquire)) {
            throw std::runtime_error("KVStore is closed");
        }

        const std::uint64_t seq = next_sequence_.fetch_add(1, std::memory_order_relaxed);
        const std::uint64_t wal_bytes = active_wal_.append(
            WALRecord{seq, RecordType::kDelete, key, ""});

        metrics_.logical_bytes_written.fetch_add(key.size(), std::memory_order_relaxed);
        metrics_.wal_bytes_written.fetch_add(wal_bytes, std::memory_order_relaxed);

        {
            std::unique_lock<std::shared_mutex> state_lock(state_mutex_);
            active_memtable_->remove(key, seq);
            should_flush = active_memtable_->approximateSizeBytes() >=
                           config_.memtable_flush_threshold_bytes;
        }
    }

    if (should_flush) {
        maybeFlush();
    }
}

std::optional<std::string> KVStore::get(const std::string& key) const {
    if (!open_.load(std::memory_order_acquire)) {
        throw std::runtime_error("KVStore is closed");
    }

    metrics_.total_gets.fetch_add(1, std::memory_order_relaxed);

    std::vector<std::shared_ptr<SSTableReader>> ssts_snapshot;
    {
        std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
        if (auto entry = active_memtable_->get(key); entry.has_value()) {
            metrics_.memtable_hits.fetch_add(1, std::memory_order_relaxed);
            if (entry->is_tombstone) {
                return std::nullopt;
            }
            return entry->value;
        }
        if (immutable_memtable_ != nullptr) {
            if (auto entry = immutable_memtable_->get(key); entry.has_value()) {
                metrics_.memtable_hits.fetch_add(1, std::memory_order_relaxed);
                if (entry->is_tombstone) {
                    return std::nullopt;
                }
                return entry->value;
            }
        }
        ssts_snapshot = sstables_;
    }

    const bool use_bloom = enable_bloom_filters_.load(std::memory_order_acquire);
    const bool verify_crc = config_.verify_checksums_on_read;

    // Search SSTables from newest to oldest.
    for (auto it = ssts_snapshot.rbegin(); it != ssts_snapshot.rend(); ++it) {
        if (auto entry = (*it)->get(key, use_bloom, verify_crc, &metrics_); entry.has_value()) {
            if (entry->is_tombstone) {
                return std::nullopt;
            }
            return entry->value;
        }
    }

    return std::nullopt;
}

std::vector<KeyValue> KVStore::rangeScan(const std::string& start_key,
                                         const std::string& end_key) const {
    if (!open_.load(std::memory_order_acquire)) {
        throw std::runtime_error("KVStore is closed");
    }
    if (start_key > end_key) {
        return {};
    }

    std::vector<std::pair<std::string, ValueEntry>> active_entries;
    std::vector<std::pair<std::string, ValueEntry>> imm_entries;
    std::vector<std::shared_ptr<SSTableReader>> ssts_snapshot;
    {
        std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
        active_entries = active_memtable_->rangeScan(start_key, end_key);
        if (immutable_memtable_ != nullptr) {
            imm_entries = immutable_memtable_->rangeScan(start_key, end_key);
        }
        ssts_snapshot = sstables_;
    }

    // Build unified streaming sources ordered from oldest (rank 0) to newest.
    // SSTables are 0..N-1, immutable MemTable is N, active MemTable is N+1.
    struct Source {
        std::size_t rank = 0;
        bool is_mem = false;
        std::vector<std::pair<std::string, ValueEntry>> mem_vec;
        std::size_t mem_pos = 0;
        std::unique_ptr<SSTableReader::Iterator> sst_it;

        bool valid() const {
            if (is_mem) {
                return mem_pos < mem_vec.size();
            }
            return sst_it != nullptr && sst_it->valid();
        }
        const std::string& key() const {
            return is_mem ? mem_vec[mem_pos].first : sst_it->key();
        }
        const ValueEntry& value() const {
            return is_mem ? mem_vec[mem_pos].second : sst_it->value();
        }
        void next() {
            if (is_mem) {
                ++mem_pos;
            } else {
                sst_it->next();
            }
        }
    };

    std::vector<Source> sources;
    sources.reserve(ssts_snapshot.size() + 2);

    std::size_t rank = 0;
    for (const auto& sst : ssts_snapshot) {
        if (sst->recordCount() == 0 || end_key < sst->minKey() || start_key > sst->maxKey()) {
            continue;
        }
        Source s;
        s.rank = rank++;
        s.is_mem = false;
        s.sst_it = sst->newIterator(&start_key, &metrics_);
        while (s.sst_it->valid() && s.sst_it->key() < start_key) {
            s.sst_it->next();
        }
        if (s.sst_it->valid() && s.sst_it->key() <= end_key) {
            sources.push_back(std::move(s));
        }
    }

    if (!imm_entries.empty()) {
        Source s;
        s.rank = rank++;
        s.is_mem = true;
        s.mem_vec = std::move(imm_entries);
        sources.push_back(std::move(s));
    }

    if (!active_entries.empty()) {
        Source s;
        s.rank = rank++;
        s.is_mem = true;
        s.mem_vec = std::move(active_entries);
        sources.push_back(std::move(s));
    }

    struct HeapNode {
        std::string key;
        std::size_t source_idx = 0;
        std::size_t rank = 0;
    };
    struct HeapCmp {
        bool operator()(const HeapNode& a, const HeapNode& b) const {
            if (a.key != b.key) {
                return a.key > b.key;
            }
            return a.rank < b.rank;
        }
    };

    std::priority_queue<HeapNode, std::vector<HeapNode>, HeapCmp> pq;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        if (sources[i].valid() && sources[i].key() <= end_key) {
            pq.push(HeapNode{sources[i].key(), i, sources[i].rank});
        }
    }

    std::vector<KeyValue> result;
    while (!pq.empty()) {
        const HeapNode top = pq.top();
        pq.pop();

        const std::string cur_key = top.key;
        const ValueEntry newest_entry = sources[top.source_idx].value();

        sources[top.source_idx].next();
        if (sources[top.source_idx].valid() && sources[top.source_idx].key() <= end_key) {
            pq.push(HeapNode{sources[top.source_idx].key(),
                             top.source_idx,
                             sources[top.source_idx].rank});
        }

        while (!pq.empty() && pq.top().key == cur_key) {
            const std::size_t dup = pq.top().source_idx;
            pq.pop();
            sources[dup].next();
            if (sources[dup].valid() && sources[dup].key() <= end_key) {
                pq.push(HeapNode{sources[dup].key(), dup, sources[dup].rank});
            }
        }

        if (!newest_entry.is_tombstone) {
            result.push_back(KeyValue{cur_key, newest_entry.value});
        }
    }

    return result;
}

void KVStore::maybeFlush() {
    flushInternal(false);
    bool need_compact = false;
    {
        std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
        need_compact = config_.enable_auto_compaction &&
                       sstables_.size() >= config_.compaction_sstable_threshold;
    }
    if (need_compact) {
        compactInternal(false);
    }
}

void KVStore::flush() {
    if (!open_.load(std::memory_order_acquire)) {
        throw std::runtime_error("KVStore is closed");
    }
    flushInternal(true);
    bool need_compact = false;
    {
        std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
        need_compact = config_.enable_auto_compaction &&
                       sstables_.size() >= config_.compaction_sstable_threshold;
    }
    if (need_compact) {
        compactInternal(false);
    }
}

void KVStore::flushInternal(bool force) {
    std::lock_guard<std::mutex> flush_lock(flush_mutex_);

    std::uint64_t new_min_wal_id = 0;

    {
        std::lock_guard<std::mutex> write_lock(write_mutex_);
        if (!open_.load(std::memory_order_acquire)) {
            return;
        }
        if (active_memtable_->empty()) {
            return;
        }
        if (!force && active_memtable_->approximateSizeBytes() <
                          config_.memtable_flush_threshold_bytes) {
            return;
        }

        // Rotate WAL first so new writes go to the new WAL segment.
        const std::uint64_t wal_flush_bytes = active_wal_.flush(true);
        metrics_.wal_bytes_written.fetch_add(wal_flush_bytes, std::memory_order_relaxed);
        active_wal_.close();

        new_min_wal_id = next_wal_id_++;
        const std::uint64_t hdr_bytes = active_wal_.open(
            db_dir_ / formatWALFilename(new_min_wal_id), new_min_wal_id, config_.wal_sync_mode);
        metrics_.wal_bytes_written.fetch_add(hdr_bytes, std::memory_order_relaxed);

        {
            std::unique_lock<std::shared_mutex> state_lock(state_mutex_);
            immutable_memtable_ = std::move(active_memtable_);
            active_memtable_ = std::make_unique<MemTable>();
        }
    }

    const std::uint64_t sst_id = next_sstable_id_.fetch_add(1, std::memory_order_relaxed);
    const std::filesystem::path sst_path = db_dir_ / formatSSTableFilename(sst_id);
    const std::filesystem::path bloom_path = db_dir_ / formatBloomFilename(sst_id);

    SSTableBuildResult built;
    try {
        SSTableBuilder builder(sst_path,
                               bloom_path,
                               sst_id,
                               immutable_memtable_->entryCount(),
                               config_.bloom_false_positive_rate,
                               config_.sstable_index_interval);
        for (const auto& [key, entry] : immutable_memtable_->entries()) {
            builder.add(key, entry);
        }
        built = builder.finish();
    } catch (...) {
        // Restore state is still safe in WAL if flush throws before manifest commit.
        throw;
    }

    metrics_.sstable_bytes_written.fetch_add(built.metadata.file_size_bytes,
                                             std::memory_order_relaxed);
    metrics_.bloom_bytes_written.fetch_add(built.bloom_bytes_written,
                                           std::memory_order_relaxed);

    auto reader = SSTableReader::open(sst_path,
                                      bloom_path,
                                      sst_id,
                                      config_.verify_checksums_on_read,
                                      config_.max_record_payload_bytes);

    {
        std::lock_guard<std::mutex> manifest_lock(manifest_mutex_);
        ManifestData manifest_data;
        {
            std::unique_lock<std::shared_mutex> state_lock(state_mutex_);
            sstables_.push_back(std::move(reader));
            immutable_memtable_.reset();
            min_wal_id_ = new_min_wal_id;

            manifest_data.next_sstable_id = next_sstable_id_.load(std::memory_order_relaxed);
            manifest_data.next_sequence = next_sequence_.load(std::memory_order_relaxed);
            manifest_data.min_wal_id = min_wal_id_;
            manifest_data.sstables.reserve(sstables_.size());
            for (const auto& s : sstables_) {
                manifest_data.sstables.push_back(s->metadata());
            }
        }
        const std::uint64_t manifest_bytes = Manifest::save(db_dir_, manifest_data);
        metrics_.manifest_bytes_written.fetch_add(manifest_bytes, std::memory_order_relaxed);
    }

    deleteWalSegmentsBelow(new_min_wal_id);
    metrics_.flushes_completed.fetch_add(1, std::memory_order_relaxed);
}

void KVStore::compact() {
    if (!open_.load(std::memory_order_acquire)) {
        throw std::runtime_error("KVStore is closed");
    }
    compactInternal(true);
}

void KVStore::compactInternal(bool force) {
    std::lock_guard<std::mutex> compact_lock(compaction_mutex_);

    std::vector<std::shared_ptr<SSTableReader>> inputs;
    {
        std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
        if (sstables_.empty()) {
            return;
        }
        if (!force && sstables_.size() < config_.compaction_sstable_threshold) {
            return;
        }
        if (!force && sstables_.size() < 2) {
            return;
        }
        inputs = sstables_;
    }

    const std::uint64_t out_id = next_sstable_id_.fetch_add(1, std::memory_order_relaxed);
    const std::filesystem::path out_sst_path = db_dir_ / formatSSTableFilename(out_id);
    const std::filesystem::path out_bloom_path = db_dir_ / formatBloomFilename(out_id);

    // Since we snapshot the oldest-to-newest prefix of ALL current SSTables,
    // there are no older SSTables below inputs, so tombstones can be dropped safely.
    const bool drop_tombstones = true;
    SSTableBuildResult built = Compactor::compact(inputs,
                                                  out_sst_path,
                                                  out_bloom_path,
                                                  out_id,
                                                  config_.bloom_false_positive_rate,
                                                  config_.sstable_index_interval,
                                                  drop_tombstones,
                                                  &metrics_);

    metrics_.sstable_bytes_written.fetch_add(built.metadata.file_size_bytes,
                                             std::memory_order_relaxed);
    metrics_.bloom_bytes_written.fetch_add(built.bloom_bytes_written,
                                           std::memory_order_relaxed);

    auto new_reader = SSTableReader::open(out_sst_path,
                                          out_bloom_path,
                                          out_id,
                                          config_.verify_checksums_on_read,
                                          config_.max_record_payload_bytes);

    {
        std::lock_guard<std::mutex> manifest_lock(manifest_mutex_);
        ManifestData manifest_data;
        {
            std::unique_lock<std::shared_mutex> state_lock(state_mutex_);
            // Replace the compacted prefix [0..inputs.size()) with new_reader,
            // preserving any newer SSTables flushed concurrently during compaction.
            std::vector<std::shared_ptr<SSTableReader>> updated;
            updated.reserve(1 + sstables_.size());
            if (new_reader->recordCount() > 0) {
                updated.push_back(std::move(new_reader));
            } else {
                // Empty compacted SSTable: mark it obsolete too so no dead empty file stays.
                new_reader->markObsoleteForDeletion();
            }

            if (sstables_.size() > inputs.size()) {
                updated.insert(updated.end(),
                               sstables_.begin() + static_cast<std::ptrdiff_t>(inputs.size()),
                               sstables_.end());
            }

            sstables_ = std::move(updated);

            manifest_data.next_sstable_id = next_sstable_id_.load(std::memory_order_relaxed);
            manifest_data.next_sequence = next_sequence_.load(std::memory_order_relaxed);
            manifest_data.min_wal_id = min_wal_id_;
            manifest_data.sstables.reserve(sstables_.size());
            for (const auto& s : sstables_) {
                manifest_data.sstables.push_back(s->metadata());
            }
        }

        const std::uint64_t manifest_bytes = Manifest::save(db_dir_, manifest_data);
        metrics_.manifest_bytes_written.fetch_add(manifest_bytes, std::memory_order_relaxed);
    }

    // Mark obsolete SSTables for deletion only AFTER the manifest is committed.
    // Any concurrent reader holding a shared_ptr finishes safely before unlink.
    for (auto& old_sst : inputs) {
        old_sst->markObsoleteForDeletion();
    }

    metrics_.compactions_completed.fetch_add(1, std::memory_order_relaxed);
}

void KVStore::close() {
    if (!open_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    std::lock_guard<std::mutex> flush_lock(flush_mutex_);
    std::lock_guard<std::mutex> compact_lock(compaction_mutex_);
    std::lock_guard<std::mutex> write_lock(write_mutex_);

    const std::uint64_t flushed = active_wal_.flush(true);
    metrics_.wal_bytes_written.fetch_add(flushed, std::memory_order_relaxed);
    active_wal_.close();

    std::unique_lock<std::shared_mutex> state_lock(state_mutex_);
    sstables_.clear();
    immutable_memtable_.reset();
    if (active_memtable_ != nullptr) {
        active_memtable_->clear();
    }
}

EngineStats KVStore::stats() const {
    std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
    const std::size_t entries = active_memtable_ ? active_memtable_->entryCount() : 0;
    const std::size_t bytes = active_memtable_ ? active_memtable_->approximateSizeBytes() : 0;
    return metrics_.snapshot(sstables_.size(), entries, bytes);
}

std::size_t KVStore::sstableCount() const {
    std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
    return sstables_.size();
}

}  // namespace lsm
