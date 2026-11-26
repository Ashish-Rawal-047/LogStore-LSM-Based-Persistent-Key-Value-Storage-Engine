#include "lsm/memtable.h"

namespace lsm {

void MemTable::put(const std::string& key, const std::string& value, std::uint64_t sequence) {
    auto it = table_.find(key);
    if (it != table_.end()) {
        approximate_size_bytes_ -= it->second.value.size();
        approximate_size_bytes_ += value.size();
        it->second.value = value;
        it->second.is_tombstone = false;
        it->second.sequence = sequence;
    } else {
        table_.emplace(key, ValueEntry{value, false, sequence});
        approximate_size_bytes_ += key.size() + value.size() + sizeof(ValueEntry) +
                                   kNodeOverheadBytes;
    }
}

void MemTable::remove(const std::string& key, std::uint64_t sequence) {
    auto it = table_.find(key);
    if (it != table_.end()) {
        approximate_size_bytes_ -= it->second.value.size();
        it->second.value.clear();
        it->second.is_tombstone = true;
        it->second.sequence = sequence;
    } else {
        table_.emplace(key, ValueEntry{"", true, sequence});
        approximate_size_bytes_ += key.size() + sizeof(ValueEntry) + kNodeOverheadBytes;
    }
}

std::optional<ValueEntry> MemTable::get(const std::string& key) const {
    auto it = table_.find(key);
    if (it == table_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<std::pair<std::string, ValueEntry>> MemTable::rangeScan(
    const std::string& start_key,
    const std::string& end_key) const {
    std::vector<std::pair<std::string, ValueEntry>> results;
    if (start_key > end_key || table_.empty()) {
        return results;
    }

    for (auto it = table_.lower_bound(start_key);
         it != table_.end() && it->first <= end_key;
         ++it) {
        results.emplace_back(it->first, it->second);
    }
    return results;
}

void MemTable::clear() {
    table_.clear();
    approximate_size_bytes_ = 0;
}

}  // namespace lsm
