#include "lsm/sstable.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>

#include "lsm/utilities.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lsm {

namespace {

int openTempWriteFd(const std::filesystem::path& path) {
#ifdef _WIN32
    return _wopen(path.c_str(),
                  _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY,
                  _S_IREAD | _S_IWRITE);
#else
    return ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
#endif
}

void closeWriteFd(int& fd) {
    if (fd >= 0) {
#ifdef _WIN32
        _close(fd);
#else
        ::close(fd);
#endif
        fd = -1;
    }
}

}  // namespace

// ============================================================================
// SSTableBuilder
// ============================================================================

SSTableBuilder::SSTableBuilder(const std::filesystem::path& sst_path,
                               const std::filesystem::path& bloom_path,
                               std::uint64_t sstable_id,
                               std::size_t expected_elements,
                               double bloom_fp_rate,
                               std::size_t index_interval)
    : sst_path_(sst_path),
      sst_tmp_path_(sst_path),
      bloom_path_(bloom_path),
      sstable_id_(sstable_id),
      index_interval_(std::max<std::size_t>(index_interval, 1)),
      bloom_filter_(expected_elements, bloom_fp_rate) {
    sst_tmp_path_ += ".tmp";
    write_buffer_.reserve(kBufferCapacity);

    fd_ = openTempWriteFd(sst_tmp_path_);
    if (fd_ < 0) {
        throw std::runtime_error("Failed to create temp SSTable file: " + sst_tmp_path_.string());
    }

    std::vector<std::uint8_t> header;
    header.reserve(kHeaderSize);
    appendU32(header, kMagic);
    appendU32(header, kVersion);
    appendU64(header, sstable_id_);
    writeBuffered(header.data(), header.size());
    current_offset_ = kHeaderSize;
}

SSTableBuilder::~SSTableBuilder() {
    if (!finished_ && fd_ >= 0) {
        abort();
    }
}

void SSTableBuilder::writeBuffered(const std::uint8_t* data, std::size_t length) {
    if (length >= kBufferCapacity) {
        flushWriteBuffer();
        const std::uint8_t* ptr = data;
        std::size_t remaining = length;
        while (remaining > 0) {
#ifdef _WIN32
            unsigned int chunk = remaining > 0x7FFFFFFFU
                                     ? 0x7FFFFFFFU
                                     : static_cast<unsigned int>(remaining);
            int written = _write(fd_, ptr, chunk);
#else
            ssize_t written = ::write(fd_, ptr, remaining);
#endif
            if (written < 0) {
#ifndef _WIN32
                if (errno == EINTR) {
                    continue;
                }
#endif
                throw std::runtime_error("Failed writing SSTable data");
            }
            ptr += written;
            remaining -= static_cast<std::size_t>(written);
        }
        return;
    }

    if (write_buffer_.size() + length > kBufferCapacity) {
        flushWriteBuffer();
    }
    write_buffer_.insert(write_buffer_.end(), data, data + length);
}

void SSTableBuilder::flushWriteBuffer() {
    if (write_buffer_.empty()) {
        return;
    }
    const std::uint8_t* ptr = write_buffer_.data();
    std::size_t remaining = write_buffer_.size();
    while (remaining > 0) {
#ifdef _WIN32
        unsigned int chunk = remaining > 0x7FFFFFFFU
                                 ? 0x7FFFFFFFU
                                 : static_cast<unsigned int>(remaining);
        int written = _write(fd_, ptr, chunk);
#else
        ssize_t written = ::write(fd_, ptr, remaining);
#endif
        if (written < 0) {
#ifndef _WIN32
            if (errno == EINTR) {
                continue;
            }
#endif
            throw std::runtime_error("Failed flushing SSTable buffer");
        }
        ptr += written;
        remaining -= static_cast<std::size_t>(written);
    }
    write_buffer_.clear();
}

void SSTableBuilder::add(const std::string& key, const ValueEntry& entry) {
    if (finished_) {
        throw std::runtime_error("Cannot add to finalized SSTableBuilder");
    }
    if (has_last_key_ && key <= last_key_) {
        throw std::invalid_argument("SSTableBuilder keys must be added in strictly sorted order");
    }

    if (record_count_ % index_interval_ == 0) {
        sparse_index_.push_back(SparseIndexEntry{key, current_offset_});
    }

    bloom_filter_.add(key);

    static const std::string kEmptyValue;
    const std::uint8_t rec_type = static_cast<std::uint8_t>(
        entry.is_tombstone ? RecordType::kDelete : RecordType::kPut);
    const std::string& val = entry.is_tombstone ? kEmptyValue : entry.value;

    std::vector<std::uint8_t> rec;
    rec.reserve(kRecordHeaderSize + key.size() + val.size());
    appendU32(rec, 0);  // CRC32 placeholder
    appendU64(rec, entry.sequence);
    rec.push_back(rec_type);
    appendU32(rec, static_cast<std::uint32_t>(key.size()));
    appendU32(rec, static_cast<std::uint32_t>(val.size()));
    rec.insert(rec.end(), key.begin(), key.end());
    rec.insert(rec.end(), val.begin(), val.end());

    const std::uint32_t checksum = crc32(rec.data() + 4, rec.size() - 4);
    rec[0] = static_cast<std::uint8_t>(checksum & 0xFFU);
    rec[1] = static_cast<std::uint8_t>((checksum >> 8) & 0xFFU);
    rec[2] = static_cast<std::uint8_t>((checksum >> 16) & 0xFFU);
    rec[3] = static_cast<std::uint8_t>((checksum >> 24) & 0xFFU);

    writeBuffered(rec.data(), rec.size());

    current_offset_ += rec.size();
    ++record_count_;
    if (entry.sequence > max_sequence_) {
        max_sequence_ = entry.sequence;
    }
    last_key_ = key;
    has_last_key_ = true;
}

SSTableBuildResult SSTableBuilder::finish() {
    if (finished_) {
        throw std::runtime_error("SSTableBuilder already finished");
    }

    const std::uint64_t index_offset = current_offset_;

    // Serialize Sparse Index Section.
    std::vector<std::uint8_t> index_buf;
    appendU64(index_buf, static_cast<std::uint64_t>(sparse_index_.size()));
    for (const auto& entry : sparse_index_) {
        appendU32(index_buf, static_cast<std::uint32_t>(entry.key.size()));
        index_buf.insert(index_buf.end(), entry.key.begin(), entry.key.end());
        appendU64(index_buf, entry.offset);
    }
    if (has_last_key_) {
        index_buf.push_back(1);
        appendU32(index_buf, static_cast<std::uint32_t>(last_key_.size()));
        index_buf.insert(index_buf.end(), last_key_.begin(), last_key_.end());
    } else {
        index_buf.push_back(0);
    }

    const std::uint64_t index_size = index_buf.size();

    // Build 48-byte Footer.
    std::vector<std::uint8_t> footer;
    footer.reserve(kFooterSize);
    appendU64(footer, index_offset);
    appendU64(footer, index_size);
    appendU64(footer, record_count_);
    appendU64(footer, max_sequence_);

    // MetaCRC32 covers the entire Sparse Index Section + first 32 bytes of Footer.
    std::vector<std::uint8_t> crc_input;
    crc_input.reserve(index_buf.size() + 32);
    crc_input.insert(crc_input.end(), index_buf.begin(), index_buf.end());
    crc_input.insert(crc_input.end(), footer.begin(), footer.begin() + 32);
    const std::uint32_t meta_crc = crc32(crc_input);

    appendU32(footer, meta_crc);
    appendU32(footer, kVersion);
    appendU32(footer, kMagic);
    appendU32(footer, 0);  // Reserved flags

    writeBuffered(index_buf.data(), index_buf.size());
    writeBuffered(footer.data(), footer.size());
    flushWriteBuffer();

    const std::uint64_t total_size = index_offset + index_size + kFooterSize;

    if (!syncFileDescriptor(fd_)) {
        abort();
        throw std::runtime_error("Failed to sync SSTable temp file: " + sst_tmp_path_.string());
    }
    closeWriteFd(fd_);

    // Write companion Bloom filter atomically before committing SSTable.
    const std::uint64_t bloom_bytes = bloom_filter_.saveToFile(bloom_path_);
    atomicReplaceFile(sst_tmp_path_, sst_path_);
    finished_ = true;

    SSTableBuildResult result;
    result.metadata.id = sstable_id_;
    result.metadata.record_count = record_count_;
    result.metadata.file_size_bytes = total_size;
    result.metadata.max_sequence = max_sequence_;
    result.metadata.filename = sst_path_.filename().string();
    result.bloom_bytes_written = bloom_bytes;
    return result;
}

void SSTableBuilder::abort() {
    closeWriteFd(fd_);
    std::error_code ec;
    std::filesystem::remove(sst_tmp_path_, ec);
    finished_ = true;
}

// ============================================================================
// SSTableReader::Iterator
// ============================================================================

SSTableReader::Iterator::Iterator(const std::filesystem::path& path,
                                  std::uint64_t start_offset,
                                  std::uint64_t data_end_offset,
                                  bool verify_checksums,
                                  std::size_t max_payload_bytes,
                                  AtomicEngineMetrics* metrics)
    : stream_(path, std::ios::binary),
      current_offset_(start_offset),
      data_end_offset_(data_end_offset),
      verify_checksums_(verify_checksums),
      max_payload_bytes_(max_payload_bytes),
      metrics_(metrics) {
    if (!stream_.is_open()) {
        throw std::runtime_error("Failed to open SSTable for iteration: " + path.string());
    }
    stream_.seekg(static_cast<std::streamoff>(start_offset), std::ios::beg);
    readNextRecord();
}

void SSTableReader::Iterator::next() {
    if (!valid_) {
        return;
    }
    readNextRecord();
}

void SSTableReader::Iterator::readNextRecord() {
    if (current_offset_ >= data_end_offset_) {
        valid_ = false;
        return;
    }
    if (current_offset_ + SSTableBuilder::kRecordHeaderSize > data_end_offset_) {
        throw std::runtime_error("Corrupted SSTable: truncated record header during scan");
    }

    std::uint8_t hdr[SSTableBuilder::kRecordHeaderSize];
    if (!stream_.read(reinterpret_cast<char*>(hdr), sizeof(hdr))) {
        throw std::runtime_error("Corrupted SSTable: unexpected EOF reading record header");
    }

    const std::uint32_t stored_crc = decodeU32(hdr);
    const std::uint64_t seq = decodeU64(hdr + 4);
    const std::uint8_t raw_op = hdr[12];
    const std::uint32_t key_len = decodeU32(hdr + 13);
    const std::uint32_t val_len = decodeU32(hdr + 17);

    if (raw_op != static_cast<std::uint8_t>(RecordType::kPut) &&
        raw_op != static_cast<std::uint8_t>(RecordType::kDelete)) {
        throw std::runtime_error("Corrupted SSTable: invalid record type");
    }

    const std::size_t payload_len = static_cast<std::size_t>(key_len) +
                                    static_cast<std::size_t>(val_len);
    if (key_len > max_payload_bytes_ || val_len > max_payload_bytes_ ||
        payload_len > max_payload_bytes_ ||
        current_offset_ + SSTableBuilder::kRecordHeaderSize + payload_len > data_end_offset_) {
        throw std::runtime_error("Corrupted SSTable: invalid record payload length");
    }

    std::vector<std::uint8_t> payload(payload_len);
    if (payload_len > 0) {
        if (!stream_.read(reinterpret_cast<char*>(payload.data()),
                          static_cast<std::streamsize>(payload_len))) {
            throw std::runtime_error("Corrupted SSTable: unexpected EOF reading record payload");
        }
    }

    if (verify_checksums_) {
        std::vector<std::uint8_t> crc_buf;
        crc_buf.reserve((SSTableBuilder::kRecordHeaderSize - 4) + payload_len);
        crc_buf.insert(crc_buf.end(), hdr + 4, hdr + SSTableBuilder::kRecordHeaderSize);
        crc_buf.insert(crc_buf.end(), payload.begin(), payload.end());
        if (crc32(crc_buf) != stored_crc) {
            throw std::runtime_error("Corrupted SSTable: record CRC32 mismatch");
        }
    }

    current_key_.assign(reinterpret_cast<const char*>(payload.data()), key_len);
    current_entry_.is_tombstone = (raw_op == static_cast<std::uint8_t>(RecordType::kDelete));
    current_entry_.sequence = seq;
    if (current_entry_.is_tombstone) {
        current_entry_.value.clear();
    } else {
        current_entry_.value.assign(reinterpret_cast<const char*>(payload.data() + key_len),
                                    val_len);
    }

    const std::uint64_t bytes_read = SSTableBuilder::kRecordHeaderSize + payload_len;
    current_offset_ += bytes_read;
    if (metrics_ != nullptr) {
        metrics_->sstable_bytes_read.fetch_add(bytes_read, std::memory_order_relaxed);
    }
    valid_ = true;
}

// ============================================================================
// SSTableReader
// ============================================================================

SSTableReader::~SSTableReader() {
    if (read_stream_.is_open()) {
        read_stream_.close();
    }
    if (obsolete_.load(std::memory_order_acquire)) {
        std::error_code ec;
        std::filesystem::remove(sst_path_, ec);
        std::filesystem::remove(bloom_path_, ec);
    }
}

void SSTableReader::markObsoleteForDeletion() {
    obsolete_.store(true, std::memory_order_release);
}

std::shared_ptr<SSTableReader> SSTableReader::open(const std::filesystem::path& sst_path,
                                                   const std::filesystem::path& bloom_path,
                                                   std::uint64_t id,
                                                   bool verify_checksums,
                                                   std::size_t max_payload_bytes) {
    std::ifstream in(sst_path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        throw std::runtime_error("Failed to open SSTable: " + sst_path.string());
    }

    const std::streamoff end_pos = in.tellg();
    if (end_pos < static_cast<std::streamoff>(SSTableBuilder::kHeaderSize +
                                              SSTableBuilder::kFooterSize)) {
        throw std::runtime_error("Corrupted SSTable (too small): " + sst_path.string());
    }
    const std::uint64_t file_size = static_cast<std::uint64_t>(end_pos);

    // Validate 16-byte header.
    std::uint8_t hdr[SSTableBuilder::kHeaderSize];
    in.seekg(0, std::ios::beg);
    if (!in.read(reinterpret_cast<char*>(hdr), sizeof(hdr))) {
        throw std::runtime_error("Failed to read SSTable header: " + sst_path.string());
    }
    if (decodeU32(hdr) != SSTableBuilder::kMagic ||
        decodeU32(hdr + 4) != SSTableBuilder::kVersion) {
        throw std::runtime_error("Corrupted SSTable header magic/version: " + sst_path.string());
    }

    // Validate 48-byte footer.
    std::uint8_t footer[SSTableBuilder::kFooterSize];
    in.seekg(static_cast<std::streamoff>(file_size - SSTableBuilder::kFooterSize), std::ios::beg);
    if (!in.read(reinterpret_cast<char*>(footer), sizeof(footer))) {
        throw std::runtime_error("Failed to read SSTable footer: " + sst_path.string());
    }

    const std::uint64_t index_offset = decodeU64(footer);
    const std::uint64_t index_size = decodeU64(footer + 8);
    const std::uint64_t record_count = decodeU64(footer + 16);
    const std::uint64_t max_sequence = decodeU64(footer + 24);
    const std::uint32_t meta_crc = decodeU32(footer + 32);
    const std::uint32_t footer_version = decodeU32(footer + 36);
    const std::uint32_t footer_magic = decodeU32(footer + 40);

    if (footer_magic != SSTableBuilder::kMagic ||
        footer_version != SSTableBuilder::kVersion) {
        throw std::runtime_error("Corrupted SSTable footer magic/version: " + sst_path.string());
    }
    if (index_offset < SSTableBuilder::kHeaderSize ||
        index_offset + index_size + SSTableBuilder::kFooterSize != file_size) {
        throw std::runtime_error("Corrupted SSTable layout offsets: " + sst_path.string());
    }

    // Read and verify Sparse Index Section.
    std::vector<std::uint8_t> index_buf(static_cast<std::size_t>(index_size));
    in.seekg(static_cast<std::streamoff>(index_offset), std::ios::beg);
    if (index_size > 0 &&
        !in.read(reinterpret_cast<char*>(index_buf.data()),
                 static_cast<std::streamsize>(index_size))) {
        throw std::runtime_error("Failed to read SSTable sparse index: " + sst_path.string());
    }

    std::vector<std::uint8_t> crc_input;
    crc_input.reserve(index_buf.size() + 32);
    crc_input.insert(crc_input.end(), index_buf.begin(), index_buf.end());
    crc_input.insert(crc_input.end(), footer, footer + 32);
    if (crc32(crc_input) != meta_crc) {
        throw std::runtime_error("Corrupted SSTable metadata CRC32 mismatch: " +
                                 sst_path.string());
    }

    if (index_buf.size() < 9) {
        throw std::runtime_error("Corrupted SSTable index buffer: " + sst_path.string());
    }

    std::size_t pos = 0;
    const std::uint64_t index_count = decodeU64(index_buf.data() + pos);
    pos += 8;

    std::vector<SparseIndexEntry> sparse_index;
    sparse_index.reserve(static_cast<std::size_t>(index_count));
    for (std::uint64_t i = 0; i < index_count; ++i) {
        if (pos + 4 > index_buf.size()) {
            throw std::runtime_error("Corrupted SSTable sparse index entry");
        }
        const std::uint32_t klen = decodeU32(index_buf.data() + pos);
        pos += 4;
        if (pos + klen + 8 > index_buf.size()) {
            throw std::runtime_error("Corrupted SSTable sparse index key/offset");
        }
        SparseIndexEntry entry;
        entry.key.assign(reinterpret_cast<const char*>(index_buf.data() + pos), klen);
        pos += klen;
        entry.offset = decodeU64(index_buf.data() + pos);
        pos += 8;
        sparse_index.push_back(std::move(entry));
    }

    if (pos >= index_buf.size()) {
        throw std::runtime_error("Corrupted SSTable missing max_key flag");
    }
    const std::uint8_t has_max_key = index_buf[pos++];
    std::string max_key;
    if (has_max_key == 1) {
        if (pos + 4 > index_buf.size()) {
            throw std::runtime_error("Corrupted SSTable max_key length");
        }
        const std::uint32_t max_klen = decodeU32(index_buf.data() + pos);
        pos += 4;
        if (pos + max_klen != index_buf.size()) {
            throw std::runtime_error("Corrupted SSTable max_key payload");
        }
        max_key.assign(reinterpret_cast<const char*>(index_buf.data() + pos), max_klen);
    } else if (pos != index_buf.size()) {
        throw std::runtime_error("Corrupted SSTable trailing index bytes");
    }

    auto reader = std::shared_ptr<SSTableReader>(new SSTableReader());
    reader->id_ = id;
    reader->sst_path_ = sst_path;
    reader->bloom_path_ = bloom_path;
    reader->file_size_ = file_size;
    reader->index_offset_ = index_offset;
    reader->record_count_ = record_count;
    reader->max_sequence_ = max_sequence;
    reader->verify_checksums_ = verify_checksums;
    reader->max_payload_bytes_ = max_payload_bytes;
    reader->sparse_index_ = std::move(sparse_index);
    if (!reader->sparse_index_.empty()) {
        reader->min_key_ = reader->sparse_index_.front().key;
    }
    reader->max_key_ = std::move(max_key);
    reader->read_stream_ = std::move(in);

    if (!bloom_path.empty() && std::filesystem::exists(bloom_path)) {
        reader->bloom_filter_ = BloomFilter::loadFromFile(bloom_path);
    }

    return reader;
}

std::size_t SSTableReader::findIndexSlot(const std::string& key) const {
    auto it = std::upper_bound(
        sparse_index_.begin(),
        sparse_index_.end(),
        key,
        [](const std::string& target, const SparseIndexEntry& entry) {
            return target < entry.key;
        });
    if (it == sparse_index_.begin()) {
        return 0;
    }
    return static_cast<std::size_t>(std::distance(sparse_index_.begin(), it) - 1);
}

std::optional<ValueEntry> SSTableReader::get(const std::string& key,
                                             bool use_bloom,
                                             bool verify_checksums,
                                             AtomicEngineMetrics* metrics) const {
    if (record_count_ == 0 || sparse_index_.empty()) {
        return std::nullopt;
    }

    if (use_bloom && bloom_filter_.has_value()) {
        if (metrics != nullptr) {
            metrics->bloom_checks.fetch_add(1, std::memory_order_relaxed);
        }
        if (!bloom_filter_->mayContain(key)) {
            if (metrics != nullptr) {
                metrics->bloom_rejects.fetch_add(1, std::memory_order_relaxed);
            }
            return std::nullopt;
        }
    }

    if (key < min_key_ || key > max_key_) {
        return std::nullopt;
    }

    const std::size_t slot = findIndexSlot(key);
    const std::uint64_t window_start = sparse_index_[slot].offset;
    const std::uint64_t window_end =
        (slot + 1 < sparse_index_.size()) ? sparse_index_[slot + 1].offset : index_offset_;
    const std::size_t window_bytes = static_cast<std::size_t>(window_end - window_start);

    std::vector<std::uint8_t> block(window_bytes);
    {
        std::lock_guard<std::mutex> lock(io_mutex_);
        read_stream_.clear();
        read_stream_.seekg(static_cast<std::streamoff>(window_start), std::ios::beg);
        if (!read_stream_.read(reinterpret_cast<char*>(block.data()),
                               static_cast<std::streamsize>(window_bytes))) {
            throw std::runtime_error("Failed reading SSTable block: " + sst_path_.string());
        }
    }

    if (metrics != nullptr) {
        metrics->sstable_disk_lookups.fetch_add(1, std::memory_order_relaxed);
        metrics->sstable_bytes_read.fetch_add(window_bytes, std::memory_order_relaxed);
    }

    std::size_t pos = 0;
    while (pos < block.size()) {
        if (pos + SSTableBuilder::kRecordHeaderSize > block.size()) {
            throw std::runtime_error("Corrupted SSTable: truncated record header in block");
        }
        const std::uint8_t* rec = block.data() + pos;
        const std::uint32_t stored_crc = decodeU32(rec);
        const std::uint64_t seq = decodeU64(rec + 4);
        const std::uint8_t raw_op = rec[12];
        const std::uint32_t key_len = decodeU32(rec + 13);
        const std::uint32_t val_len = decodeU32(rec + 17);

        if (raw_op != static_cast<std::uint8_t>(RecordType::kPut) &&
            raw_op != static_cast<std::uint8_t>(RecordType::kDelete)) {
            throw std::runtime_error("Corrupted SSTable: invalid record type in block");
        }

        const std::size_t payload_len = static_cast<std::size_t>(key_len) +
                                        static_cast<std::size_t>(val_len);
        const std::size_t total_len = SSTableBuilder::kRecordHeaderSize + payload_len;
        if (key_len > max_payload_bytes_ || val_len > max_payload_bytes_ ||
            pos + total_len > block.size()) {
            throw std::runtime_error("Corrupted SSTable: invalid record length in block");
        }

        if (verify_checksums) {
            if (crc32(rec + 4, total_len - 4) != stored_crc) {
                throw std::runtime_error("Corrupted SSTable: record CRC32 mismatch in block");
            }
        }

        const std::string rec_key(
            reinterpret_cast<const char*>(rec + SSTableBuilder::kRecordHeaderSize), key_len);
        if (rec_key == key) {
            ValueEntry entry;
            entry.is_tombstone = (raw_op == static_cast<std::uint8_t>(RecordType::kDelete));
            entry.sequence = seq;
            if (!entry.is_tombstone) {
                entry.value.assign(
                    reinterpret_cast<const char*>(rec + SSTableBuilder::kRecordHeaderSize + key_len),
                    val_len);
            }
            return entry;
        }
        if (rec_key > key) {
            return std::nullopt;
        }

        pos += total_len;
    }

    return std::nullopt;
}

std::unique_ptr<SSTableReader::Iterator> SSTableReader::newIterator(
    const std::string* start_key,
    AtomicEngineMetrics* metrics) const {
    std::uint64_t start_offset = SSTableBuilder::kHeaderSize;
    if (record_count_ == 0 || sparse_index_.empty()) {
        start_offset = index_offset_;
    } else if (start_key != nullptr) {
        if (*start_key > max_key_) {
            start_offset = index_offset_;
        } else if (*start_key > min_key_) {
            const std::size_t slot = findIndexSlot(*start_key);
            start_offset = sparse_index_[slot].offset;
        }
    }
    return std::make_unique<Iterator>(sst_path_,
                                      start_offset,
                                      index_offset_,
                                      verify_checksums_,
                                      max_payload_bytes_,
                                      metrics);
}

std::vector<std::pair<std::string, ValueEntry>> SSTableReader::rangeScan(
    const std::string& start_key,
    const std::string& end_key,
    AtomicEngineMetrics* metrics) const {
    std::vector<std::pair<std::string, ValueEntry>> out;
    if (record_count_ == 0 || start_key > end_key ||
        end_key < min_key_ || start_key > max_key_) {
        return out;
    }

    auto it = newIterator(&start_key, metrics);
    while (it->valid()) {
        if (it->key() > end_key) {
            break;
        }
        if (it->key() >= start_key) {
            out.emplace_back(it->key(), it->value());
        }
        it->next();
    }
    return out;
}

}  // namespace lsm
