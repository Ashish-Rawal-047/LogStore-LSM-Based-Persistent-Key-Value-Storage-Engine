#include "lsm/manifest.h"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

#include "lsm/utilities.h"

namespace lsm {

ManifestData Manifest::loadOrCreate(const std::filesystem::path& db_dir) {
    const std::filesystem::path manifest_path = db_dir / kFilename;
    const std::filesystem::path tmp_path = db_dir / (std::string(kFilename) + ".tmp");

    // Clean up any leftover temp file from an interrupted manifest replacement.
    if (std::filesystem::exists(tmp_path)) {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
    }

    if (!std::filesystem::exists(manifest_path)) {
        return ManifestData{};
    }

    std::ifstream in(manifest_path, std::ios::binary);
    if (!in.is_open()) {
        throw std::runtime_error("Failed to open MANIFEST: " + manifest_path.string());
    }

    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string content = buffer.str();
    if (content.empty()) {
        throw std::runtime_error("Corrupted MANIFEST: file is empty");
    }

    // Split into lines and verify trailing crc32= line.
    const std::string crc_prefix = "crc32=";
    const std::size_t crc_pos = content.rfind(crc_prefix);
    if (crc_pos == std::string::npos) {
        throw std::runtime_error("Corrupted MANIFEST: missing crc32 checksum");
    }

    const std::string body = content.substr(0, crc_pos);
    std::string crc_line = content.substr(crc_pos + crc_prefix.size());
    while (!crc_line.empty() && (crc_line.back() == '\n' || crc_line.back() == '\r')) {
        crc_line.pop_back();
    }

    std::uint32_t expected_crc = 0;
    try {
        std::size_t idx = 0;
        unsigned long parsed = std::stoul(crc_line, &idx, 16);
        if (idx != crc_line.size() || crc_line.empty()) {
            throw std::runtime_error("Invalid checksum format");
        }
        expected_crc = static_cast<std::uint32_t>(parsed);
    } catch (const std::exception&) {
        throw std::runtime_error("Corrupted MANIFEST: invalid crc32 line");
    }

    const std::uint32_t actual_crc = crc32(body.data(), body.size());
    if (actual_crc != expected_crc) {
        throw std::runtime_error("Corrupted MANIFEST: CRC32 mismatch");
    }

    ManifestData data;
    std::istringstream lines(body);
    std::string line;
    if (!std::getline(lines, line)) {
        throw std::runtime_error("Corrupted MANIFEST: missing header");
    }
    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    if (line != "LSM-MANIFEST-V1") {
        throw std::runtime_error("Unsupported or corrupted MANIFEST header: " + line);
    }

    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) {
            throw std::runtime_error("Corrupted MANIFEST line: " + line);
        }
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);

        if (key == "next_sstable_id") {
            data.next_sstable_id = std::stoull(val);
        } else if (key == "next_sequence") {
            data.next_sequence = std::stoull(val);
        } else if (key == "min_wal_id") {
            data.min_wal_id = std::stoull(val);
        } else if (key == "sstable") {
            std::istringstream ss(val);
            SSTableMetadata meta;
            if (!(ss >> meta.id >> meta.record_count >> meta.file_size_bytes >>
                  meta.max_sequence >> meta.filename)) {
                throw std::runtime_error("Corrupted MANIFEST sstable entry: " + val);
            }
            data.sstables.push_back(std::move(meta));
        } else {
            throw std::runtime_error("Unknown MANIFEST key: " + key);
        }
    }

    return data;
}

std::uint64_t Manifest::save(const std::filesystem::path& db_dir, const ManifestData& data) {
    std::ostringstream body;
    body << "LSM-MANIFEST-V1\n";
    body << "next_sstable_id=" << data.next_sstable_id << "\n";
    body << "next_sequence=" << data.next_sequence << "\n";
    body << "min_wal_id=" << data.min_wal_id << "\n";
    for (const auto& sst : data.sstables) {
        body << "sstable=" << sst.id << " " << sst.record_count << " "
             << sst.file_size_bytes << " " << sst.max_sequence << " "
             << sst.filename << "\n";
    }

    const std::string body_str = body.str();
    const std::uint32_t checksum = crc32(body_str.data(), body_str.size());

    char crc_buf[32];
    std::snprintf(crc_buf, sizeof(crc_buf), "crc32=%08x\n", checksum);

    const std::string full = body_str + crc_buf;
    return writeFileAtomically(db_dir / kFilename, full.data(), full.size());
}

}  // namespace lsm
