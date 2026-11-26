#include "lsm/compaction.h"

#include <algorithm>
#include <queue>
#include <string>
#include <vector>

namespace lsm {

namespace {

struct MergeCursor {
    std::size_t input_index = 0;  // Higher index = newer SSTable.
    std::unique_ptr<SSTableReader::Iterator> iter;
};

struct HeapItem {
    std::string key;
    std::size_t input_index = 0;
};

struct HeapCompare {
    // Min-heap by key ascending; on tie, newer input_index comes out first.
    bool operator()(const HeapItem& a, const HeapItem& b) const {
        if (a.key != b.key) {
            return a.key > b.key;
        }
        return a.input_index < b.input_index;
    }
};

}  // namespace

SSTableBuildResult Compactor::compact(const std::vector<std::shared_ptr<SSTableReader>>& inputs,
                                      const std::filesystem::path& output_sst_path,
                                      const std::filesystem::path& output_bloom_path,
                                      std::uint64_t output_id,
                                      double bloom_fp_rate,
                                      std::size_t index_interval,
                                      bool drop_tombstones,
                                      AtomicEngineMetrics* metrics) {
    std::size_t estimated_records = 0;
    std::vector<MergeCursor> cursors;
    cursors.reserve(inputs.size());

    for (std::size_t i = 0; i < inputs.size(); ++i) {
        estimated_records += static_cast<std::size_t>(inputs[i]->recordCount());
        MergeCursor cursor;
        cursor.input_index = i;
        cursor.iter = inputs[i]->newIterator(nullptr, metrics);
        cursors.push_back(std::move(cursor));
    }

    SSTableBuilder builder(output_sst_path,
                           output_bloom_path,
                           output_id,
                           std::max<std::size_t>(estimated_records, 1),
                           bloom_fp_rate,
                           index_interval);

    std::priority_queue<HeapItem, std::vector<HeapItem>, HeapCompare> min_heap;
    for (std::size_t i = 0; i < cursors.size(); ++i) {
        if (cursors[i].iter->valid()) {
            min_heap.push(HeapItem{cursors[i].iter->key(), i});
        }
    }

    while (!min_heap.empty()) {
        const HeapItem top = min_heap.top();
        min_heap.pop();

        const std::string current_key = top.key;
        const ValueEntry newest_entry = cursors[top.input_index].iter->value();

        cursors[top.input_index].iter->next();
        if (cursors[top.input_index].iter->valid()) {
            min_heap.push(HeapItem{cursors[top.input_index].iter->key(), top.input_index});
        }

        // Discard all older versions of the same key.
        while (!min_heap.empty() && min_heap.top().key == current_key) {
            const std::size_t dup_idx = min_heap.top().input_index;
            min_heap.pop();
            cursors[dup_idx].iter->next();
            if (cursors[dup_idx].iter->valid()) {
                min_heap.push(HeapItem{cursors[dup_idx].iter->key(), dup_idx});
            }
        }

        if (newest_entry.is_tombstone && drop_tombstones) {
            continue;
        }
        builder.add(current_key, newest_entry);
    }

    return builder.finish();
}

}  // namespace lsm
