#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

#include "lsm/sstable.h"

namespace lsm {

class Compactor {
public:
    // Merges input SSTables (ordered oldest to newest) into a single sorted SSTable.
    // Newer entries overwrite older entries. Tombstones are dropped only if
    // drop_tombstones is true (i.e., there are no older SSTables outside inputs).
    static SSTableBuildResult compact(const std::vector<std::shared_ptr<SSTableReader>>& inputs,
                                      const std::filesystem::path& output_sst_path,
                                      const std::filesystem::path& output_bloom_path,
                                      std::uint64_t output_id,
                                      double bloom_fp_rate,
                                      std::size_t index_interval,
                                      bool drop_tombstones,
                                      AtomicEngineMetrics* metrics = nullptr);
};

}  // namespace lsm
