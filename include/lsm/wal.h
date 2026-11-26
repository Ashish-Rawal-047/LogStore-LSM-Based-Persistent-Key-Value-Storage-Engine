#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "lsm/types.h"

namespace lsm {

struct WALReplayResult {
    std::vector<WALRecord> records;
    std::uint64_t segment_id = 0;
    std::uint64_t valid_bytes = 0;
    bool truncated_tail = false;
    bool corruption_detected = false;
    std::string error_message;
};

class WAL {
public:
    static constexpr std::uint32_t kMagic = 0x4C57414C;  // "LWAL"
    static constexpr std::uint32_t kVersion = 1;
    static constexpr std::size_t kFileHeaderSize = 16;   // Magic(4) + Version(4) + SegmentId(8)
    static constexpr std::size_t kRecordHeaderSize = 21; // CRC(4) + Seq(8) + Op(1) + KLen(4) + VLen(4)

    WAL() = default;
    ~WAL();

    WAL(const WAL&) = delete;
    WAL& operator=(const WAL&) = delete;
    WAL(WAL&& other) noexcept;
    WAL& operator=(WAL&& other) noexcept;

    // Opens (or creates) a WAL segment file for appending.
    // Returns bytes written for header if newly created.
    std::uint64_t open(const std::filesystem::path& path,
                       std::uint64_t segment_id,
                       SyncMode sync_mode,
                       std::uint64_t initial_offset = 0);

    // Serializes and appends a single WAL record. Returns physical bytes written.
    std::uint64_t append(const WALRecord& record);

    // Flushes any buffered bytes and optionally fsyncs to disk.
    std::uint64_t flush(bool force_fsync = true);

    void close();

    bool isOpen() const { return fd_ >= 0; }
    std::uint64_t segmentId() const { return segment_id_; }
    const std::filesystem::path& path() const { return path_; }

    // Serialization helpers exposed for unit testing and inspection.
    static std::vector<std::uint8_t> serializeRecord(const WALRecord& record);

    // Sequentially replays a WAL file, validating headers, lengths, and CRC32 checksums.
    static WALReplayResult replay(const std::filesystem::path& path,
                                  std::size_t max_payload_bytes = 64 * 1024 * 1024,
                                  bool truncate_corrupt_tail = false);

private:
    std::uint64_t writeRaw(const std::uint8_t* data, std::size_t length);

    int fd_ = -1;
    std::filesystem::path path_;
    std::uint64_t segment_id_ = 0;
    SyncMode sync_mode_ = SyncMode::kSync;
    std::vector<std::uint8_t> write_buffer_;
    static constexpr std::size_t kBufferThreshold = 64 * 1024;
};

}  // namespace lsm
