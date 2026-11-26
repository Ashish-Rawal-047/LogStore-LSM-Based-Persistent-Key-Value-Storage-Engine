#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "lsm/types.h"

namespace lsm {

class MemTable {
public:
    using MapType = std::map<std::string, ValueEntry>;

    MemTable() = default;

    void put(const std::string& key, const std::string& value, std::uint64_t sequence = 0);
    void remove(const std::string& key, std::uint64_t sequence = 0);

    std::optional<ValueEntry> get(const std::string& key) const;

    // Returns entries in [start_key, end_key] (inclusive), ordered by key ascending.
    std::vector<std::pair<std::string, ValueEntry>> rangeScan(const std::string& start_key,
                                                              const std::string& end_key) const;

    std::size_t approximateSizeBytes() const { return approximate_size_bytes_; }
    std::size_t entryCount() const { return table_.size(); }
    bool empty() const { return table_.empty(); }
    void clear();

    const MapType& entries() const { return table_; }

private:
    static constexpr std::size_t kNodeOverheadBytes = 48;

    MapType table_;
    std::size_t approximate_size_bytes_ = 0;
};

}  // namespace lsm
