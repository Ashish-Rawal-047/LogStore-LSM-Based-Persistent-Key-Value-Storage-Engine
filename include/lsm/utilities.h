#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace lsm {

// Standard IEEE 802.3 CRC32 checksum.
std::uint32_t crc32(const void* data, std::size_t length);
std::uint32_t crc32(const std::vector<std::uint8_t>& buffer);

// Little-endian serialization helpers.
void appendU32(std::vector<std::uint8_t>& out, std::uint32_t value);
void appendU64(std::vector<std::uint8_t>& out, std::uint64_t value);
std::uint32_t decodeU32(const std::uint8_t* data);
std::uint64_t decodeU64(const std::uint8_t* data);

// Portable 64-bit mixing hash (MurmurHash3 finalizer / SplitMix-style).
std::uint64_t hash64(const void* data, std::size_t length, std::uint64_t seed);

// Portable durable file system helpers.
// Flushes OS buffers for an open file descriptor to physical storage.
bool syncFileDescriptor(int fd);

// Truncates an open file descriptor to exact_size bytes.
bool truncateFileDescriptor(int fd, std::uint64_t exact_size);

// Flushes directory metadata (no-op on Windows where MoveFileExW write-through
// handles rename durability).
bool syncDirectory(const std::filesystem::path& dir_path);

// Atomically replaces target_path with temp_path after syncing temp_path.
void atomicReplaceFile(const std::filesystem::path& temp_path,
                       const std::filesystem::path& target_path);

// Writes an entire buffer atomically to target_path via a temp file + sync + rename.
std::uint64_t writeFileAtomically(const std::filesystem::path& target_path,
                                  const void* data,
                                  std::size_t length);

// Formats fixed-width zero-padded SSTable and WAL filenames.
std::string formatSSTableFilename(std::uint64_t id);
std::string formatBloomFilename(std::uint64_t id);
std::string formatWALFilename(std::uint64_t id);
bool parseWALFilenameId(const std::string& filename, std::uint64_t& out_id);

}  // namespace lsm
