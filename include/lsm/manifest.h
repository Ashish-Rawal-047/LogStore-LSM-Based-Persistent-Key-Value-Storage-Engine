#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

#include "lsm/types.h"

namespace lsm {

struct ManifestData {
    std::uint32_t format_version = 1;
    std::uint64_t next_sstable_id = 1;
    std::uint64_t next_sequence = 1;
    std::uint64_t min_wal_id = 1;
    std::vector<SSTableMetadata> sstables;
};

class Manifest {
public:
    static constexpr std::uint32_t kCurrentVersion = 1;
    static constexpr const char* kFilename = "MANIFEST";

    // Loads and validates MANIFEST if present; initializes defaults if absent.
    // Cleans up any leftover MANIFEST.tmp from an interrupted update.
    static ManifestData loadOrCreate(const std::filesystem::path& db_dir);

    // Atomically persists the manifest with a CRC32 integrity footer.
    // Returns physical bytes written.
    static std::uint64_t save(const std::filesystem::path& db_dir, const ManifestData& data);
};

}  // namespace lsm
