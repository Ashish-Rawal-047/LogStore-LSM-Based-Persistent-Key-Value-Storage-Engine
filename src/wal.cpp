#include "lsm/wal.h"

#include <cerrno>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <utility>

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

int openFdReadWrite(const std::filesystem::path& path, bool create) {
#ifdef _WIN32
    int flags = _O_RDWR | _O_BINARY;
    if (create) {
        flags |= _O_CREAT;
    }
    return _wopen(path.c_str(), flags, _S_IREAD | _S_IWRITE);
#else
    int flags = O_RDWR;
    if (create) {
        flags |= O_CREAT;
    }
    return ::open(path.c_str(), flags, 0644);
#endif
}

void closeFd(int& fd) {
    if (fd >= 0) {
#ifdef _WIN32
        _close(fd);
#else
        ::close(fd);
#endif
        fd = -1;
    }
}

std::uint64_t seekEndFd(int fd) {
#ifdef _WIN32
    __int64 pos = _lseeki64(fd, 0, SEEK_END);
#else
    off_t pos = ::lseek(fd, 0, SEEK_END);
#endif
    if (pos < 0) {
        throw std::runtime_error("Failed to seek to end of WAL file");
    }
    return static_cast<std::uint64_t>(pos);
}

}  // namespace

WAL::~WAL() {
    if (fd_ >= 0) {
        try {
            flush(false);
        } catch (...) {
            // Destructor must not throw.
        }
        closeFd(fd_);
    }
}

WAL::WAL(WAL&& other) noexcept
    : fd_(other.fd_),
      path_(std::move(other.path_)),
      segment_id_(other.segment_id_),
      sync_mode_(other.sync_mode_),
      write_buffer_(std::move(other.write_buffer_)) {
    other.fd_ = -1;
}

WAL& WAL::operator=(WAL&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = other.fd_;
        path_ = std::move(other.path_);
        segment_id_ = other.segment_id_;
        sync_mode_ = other.sync_mode_;
        write_buffer_ = std::move(other.write_buffer_);
        other.fd_ = -1;
    }
    return *this;
}

std::uint64_t WAL::open(const std::filesystem::path& path,
                        std::uint64_t segment_id,
                        SyncMode sync_mode,
                        std::uint64_t initial_offset) {
    close();
    path_ = path;
    segment_id_ = segment_id;
    sync_mode_ = sync_mode;

    fd_ = openFdReadWrite(path_, true);
    if (fd_ < 0) {
        throw std::runtime_error("Failed to open WAL file: " + path_.string());
    }

    std::uint64_t current_size = seekEndFd(fd_);
    std::uint64_t bytes_written = 0;

    if (current_size == 0) {
        std::vector<std::uint8_t> header;
        header.reserve(kFileHeaderSize);
        appendU32(header, kMagic);
        appendU32(header, kVersion);
        appendU64(header, segment_id_);
        bytes_written = writeRaw(header.data(), header.size());
        if (sync_mode_ == SyncMode::kSync) {
            if (!syncFileDescriptor(fd_)) {
                throw std::runtime_error("Failed to sync WAL header: " + path_.string());
            }
        }
    } else if (initial_offset > 0 && initial_offset < current_size) {
        if (!truncateFileDescriptor(fd_, initial_offset)) {
            throw std::runtime_error("Failed to truncate WAL tail: " + path_.string());
        }
        seekEndFd(fd_);
    }

    return bytes_written;
}

std::vector<std::uint8_t> WAL::serializeRecord(const WALRecord& record) {
    std::vector<std::uint8_t> out;
    out.reserve(kRecordHeaderSize + record.key.size() + record.value.size());

    // Placeholder for CRC32 at bytes [0..3].
    appendU32(out, 0);
    appendU64(out, record.sequence);
    out.push_back(static_cast<std::uint8_t>(record.type));
    appendU32(out, static_cast<std::uint32_t>(record.key.size()));
    appendU32(out, static_cast<std::uint32_t>(record.value.size()));
    out.insert(out.end(), record.key.begin(), record.key.end());
    out.insert(out.end(), record.value.begin(), record.value.end());

    const std::uint32_t checksum = crc32(out.data() + 4, out.size() - 4);
    out[0] = static_cast<std::uint8_t>(checksum & 0xFFU);
    out[1] = static_cast<std::uint8_t>((checksum >> 8) & 0xFFU);
    out[2] = static_cast<std::uint8_t>((checksum >> 16) & 0xFFU);
    out[3] = static_cast<std::uint8_t>((checksum >> 24) & 0xFFU);
    return out;
}

std::uint64_t WAL::writeRaw(const std::uint8_t* data, std::size_t length) {
    std::size_t remaining = length;
    const std::uint8_t* ptr = data;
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
            throw std::runtime_error("Failed to write to WAL: " + path_.string());
        }
        ptr += written;
        remaining -= static_cast<std::size_t>(written);
    }
    return static_cast<std::uint64_t>(length);
}

std::uint64_t WAL::append(const WALRecord& record) {
    if (fd_ < 0) {
        throw std::runtime_error("Cannot append to closed WAL");
    }

    std::vector<std::uint8_t> encoded = serializeRecord(record);

    if (sync_mode_ == SyncMode::kNone) {
        write_buffer_.insert(write_buffer_.end(), encoded.begin(), encoded.end());
        if (write_buffer_.size() >= kBufferThreshold) {
            return flush(false);
        }
        return 0;
    }

    std::uint64_t written = writeRaw(encoded.data(), encoded.size());
    if (sync_mode_ == SyncMode::kSync) {
        if (!syncFileDescriptor(fd_)) {
            throw std::runtime_error("Failed to sync WAL record: " + path_.string());
        }
    }
    return written;
}

std::uint64_t WAL::flush(bool force_fsync) {
    if (fd_ < 0) {
        return 0;
    }
    std::uint64_t bytes = 0;
    if (!write_buffer_.empty()) {
        bytes = writeRaw(write_buffer_.data(), write_buffer_.size());
        write_buffer_.clear();
    }
    if (force_fsync) {
        if (!syncFileDescriptor(fd_)) {
            throw std::runtime_error("Failed to fsync WAL: " + path_.string());
        }
    }
    return bytes;
}

void WAL::close() {
    if (fd_ >= 0) {
        flush(sync_mode_ == SyncMode::kSync);
        closeFd(fd_);
    }
}

WALReplayResult WAL::replay(const std::filesystem::path& path,
                            std::size_t max_payload_bytes,
                            bool truncate_corrupt_tail) {
    WALReplayResult result;

    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        throw std::runtime_error("Failed to open WAL for replay: " + path.string());
    }

    const std::streamoff end_pos = in.tellg();
    if (end_pos < 0) {
        throw std::runtime_error("Failed to determine WAL file size: " + path.string());
    }
    const std::size_t file_size = static_cast<std::size_t>(end_pos);
    if (file_size == 0) {
        return result;
    }

    std::vector<std::uint8_t> data(file_size);
    in.seekg(0, std::ios::beg);
    if (!in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(file_size))) {
        throw std::runtime_error("Failed to read WAL file: " + path.string());
    }
    in.close();

    if (file_size < kFileHeaderSize) {
        result.truncated_tail = true;
        result.valid_bytes = 0;
        result.error_message = "Truncated WAL file header";
        return result;
    }

    const std::uint32_t magic = decodeU32(data.data());
    const std::uint32_t version = decodeU32(data.data() + 4);
    if (magic != kMagic || version != kVersion) {
        result.corruption_detected = true;
        result.error_message = "Invalid WAL magic or version";
        return result;
    }

    result.segment_id = decodeU64(data.data() + 8);
    result.valid_bytes = kFileHeaderSize;

    std::size_t offset = kFileHeaderSize;
    while (offset < file_size) {
        const std::size_t remaining = file_size - offset;
        if (remaining < kRecordHeaderSize) {
            result.truncated_tail = true;
            result.error_message = "Truncated WAL record header at offset " + std::to_string(offset);
            break;
        }

        const std::uint8_t* rec = data.data() + offset;
        const std::uint32_t stored_crc = decodeU32(rec);
        const std::uint64_t seq = decodeU64(rec + 4);
        const std::uint8_t raw_op = rec[12];
        const std::uint32_t key_len = decodeU32(rec + 13);
        const std::uint32_t val_len = decodeU32(rec + 17);

        if (raw_op != static_cast<std::uint8_t>(RecordType::kPut) &&
            raw_op != static_cast<std::uint8_t>(RecordType::kDelete)) {
            result.corruption_detected = true;
            result.error_message = "Invalid WAL record type at offset " + std::to_string(offset);
            break;
        }

        const std::size_t payload_len = static_cast<std::size_t>(key_len) +
                                        static_cast<std::size_t>(val_len);
        if (key_len > max_payload_bytes || val_len > max_payload_bytes ||
            payload_len > max_payload_bytes) {
            result.corruption_detected = true;
            result.error_message = "WAL record exceeds max payload size at offset " +
                                   std::to_string(offset);
            break;
        }

        const std::size_t total_rec_len = kRecordHeaderSize + payload_len;
        if (total_rec_len > remaining) {
            result.truncated_tail = true;
            result.error_message = "Truncated WAL record payload at offset " +
                                   std::to_string(offset);
            break;
        }

        const std::uint32_t computed_crc = crc32(rec + 4, total_rec_len - 4);
        if (computed_crc != stored_crc) {
            result.corruption_detected = true;
            result.error_message = "WAL CRC32 mismatch at offset " + std::to_string(offset);
            break;
        }

        WALRecord wal_record;
        wal_record.sequence = seq;
        wal_record.type = static_cast<RecordType>(raw_op);
        wal_record.key.assign(reinterpret_cast<const char*>(rec + kRecordHeaderSize), key_len);
        wal_record.value.assign(reinterpret_cast<const char*>(rec + kRecordHeaderSize + key_len),
                                val_len);

        result.records.push_back(std::move(wal_record));
        offset += total_rec_len;
        result.valid_bytes = offset;
    }

    if (truncate_corrupt_tail && result.truncated_tail && !result.corruption_detected) {
        int fd = openFdReadWrite(path, false);
        if (fd >= 0) {
            truncateFileDescriptor(fd, result.valid_bytes);
            syncFileDescriptor(fd);
            closeFd(fd);
        }
    }

    return result;
}

}  // namespace lsm
