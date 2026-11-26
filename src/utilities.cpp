#include "lsm/utilities.h"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lsm {

namespace {

constexpr std::array<std::uint32_t, 256> makeCrc32Table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            if (c & 1U) {
                c = 0xEDB88320U ^ (c >> 1);
            } else {
                c >>= 1;
            }
        }
        table[i] = c;
    }
    return table;
}

constexpr auto kCrc32Table = makeCrc32Table();

}  // namespace

std::uint32_t crc32(const void* data, std::size_t length) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::size_t i = 0; i < length; ++i) {
        crc = kCrc32Table[(crc ^ bytes[i]) & 0xFFU] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFU;
}

std::uint32_t crc32(const std::vector<std::uint8_t>& buffer) {
    return crc32(buffer.data(), buffer.size());
}

void appendU32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFU));
}

void appendU64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
    }
}

std::uint32_t decodeU32(const std::uint8_t* data) {
    return static_cast<std::uint32_t>(data[0]) |
           (static_cast<std::uint32_t>(data[1]) << 8) |
           (static_cast<std::uint32_t>(data[2]) << 16) |
           (static_cast<std::uint32_t>(data[3]) << 24);
}

std::uint64_t decodeU64(const std::uint8_t* data) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= (static_cast<std::uint64_t>(data[i]) << (i * 8));
    }
    return value;
}

std::uint64_t hash64(const void* data, std::size_t length, std::uint64_t seed) {
    // FNV-1a core mixed with MurmurHash3 64-bit finalizer for strong avalanche.
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::uint64_t h = 14695981039346656037ULL ^ (seed * 0x9E3779B97F4A7C15ULL);
    for (std::size_t i = 0; i < length; ++i) {
        h ^= static_cast<std::uint64_t>(bytes[i]);
        h *= 1099511628211ULL;
    }
    h ^= static_cast<std::uint64_t>(length);
    h ^= (h >> 33);
    h *= 0xFF51AFD7ED558CCDULL;
    h ^= (h >> 33);
    h *= 0xC4CEB9FE1A85EC53ULL;
    h ^= (h >> 33);
    return h;
}

bool syncFileDescriptor(int fd) {
    if (fd < 0) {
        return false;
    }
#ifdef _WIN32
    return _commit(fd) == 0;
#else
    while (::fsync(fd) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
#endif
}

bool truncateFileDescriptor(int fd, std::uint64_t exact_size) {
    if (fd < 0) {
        return false;
    }
#ifdef _WIN32
    return _chsize_s(fd, static_cast<__int64>(exact_size)) == 0;
#else
    while (::ftruncate(fd, static_cast<off_t>(exact_size)) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
#endif
}

bool syncDirectory(const std::filesystem::path& dir_path) {
#ifdef _WIN32
    (void)dir_path;
    return true;
#else
    int fd = ::open(dir_path.c_str(), O_RDONLY);
    if (fd < 0) {
        return false;
    }
    bool ok = syncFileDescriptor(fd);
    ::close(fd);
    return ok;
#endif
}

void atomicReplaceFile(const std::filesystem::path& temp_path,
                       const std::filesystem::path& target_path) {
#ifdef _WIN32
    if (!MoveFileExW(temp_path.c_str(),
                     target_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = GetLastError();
        throw std::runtime_error("MoveFileExW failed while replacing " +
                                 target_path.string() + " (Win32 error " +
                                 std::to_string(err) + ")");
    }
#else
    std::error_code ec;
    std::filesystem::rename(temp_path, target_path, ec);
    if (ec) {
        throw std::runtime_error("rename failed while replacing " +
                                 target_path.string() + ": " + ec.message());
    }
    syncDirectory(target_path.parent_path());
#endif
}

std::uint64_t writeFileAtomically(const std::filesystem::path& target_path,
                                  const void* data,
                                  std::size_t length) {
    std::filesystem::path temp_path = target_path;
    temp_path += ".tmp";

#ifdef _WIN32
    int fd = _wopen(temp_path.c_str(),
                    _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY,
                    _S_IREAD | _S_IWRITE);
#else
    int fd = ::open(temp_path.c_str(),
                    O_WRONLY | O_CREAT | O_TRUNC,
                    0644);
#endif
    if (fd < 0) {
        throw std::runtime_error("Failed to open temp file for atomic write: " +
                                 temp_path.string());
    }

    const auto* ptr = static_cast<const std::uint8_t*>(data);
    std::size_t remaining = length;
    while (remaining > 0) {
#ifdef _WIN32
        unsigned int chunk = remaining > 0x7FFFFFFFU
                                 ? 0x7FFFFFFFU
                                 : static_cast<unsigned int>(remaining);
        int written = _write(fd, ptr, chunk);
#else
        ssize_t written = ::write(fd, ptr, remaining);
#endif
        if (written < 0) {
#ifndef _WIN32
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
#else
            _close(fd);
#endif
            std::error_code ec;
            std::filesystem::remove(temp_path, ec);
            throw std::runtime_error("Write failed for temp file: " + temp_path.string());
        }
        ptr += written;
        remaining -= static_cast<std::size_t>(written);
    }

    bool synced = syncFileDescriptor(fd);
#ifdef _WIN32
    _close(fd);
#else
    ::close(fd);
#endif
    if (!synced) {
        std::error_code ec;
        std::filesystem::remove(temp_path, ec);
        throw std::runtime_error("Failed to sync temp file: " + temp_path.string());
    }

    atomicReplaceFile(temp_path, target_path);
    return static_cast<std::uint64_t>(length);
}

std::string formatSSTableFilename(std::uint64_t id) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "sst_%06llu.sst", static_cast<unsigned long long>(id));
    return std::string(buf);
}

std::string formatBloomFilename(std::uint64_t id) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "sst_%06llu.bloom", static_cast<unsigned long long>(id));
    return std::string(buf);
}

std::string formatWALFilename(std::uint64_t id) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "wal_%06llu.log", static_cast<unsigned long long>(id));
    return std::string(buf);
}

bool parseWALFilenameId(const std::string& filename, std::uint64_t& out_id) {
    if (filename.size() < 8 || filename.compare(0, 4, "wal_") != 0) {
        return false;
    }
    const std::string suffix = ".log";
    if (filename.size() <= 4 + suffix.size() ||
        filename.compare(filename.size() - suffix.size(), suffix.size(), suffix) != 0) {
        return false;
    }
    const std::string digits = filename.substr(4, filename.size() - 4 - suffix.size());
    if (digits.empty()) {
        return false;
    }
    for (char ch : digits) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    out_id = std::stoull(digits);
    return true;
}

}  // namespace lsm
