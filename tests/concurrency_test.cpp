#include "lsm/kvstore.h"

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "test_framework.h"

using namespace lsm;

TEST_CASE(concurrent_writers_and_readers_with_flushes_and_compaction) {
    test::TempDir tmp("conc_rw");
    Config cfg;
    cfg.memtable_flush_threshold_bytes = 2048;
    cfg.compaction_sstable_threshold = 3;
    cfg.enable_auto_compaction = true;
    cfg.wal_sync_mode = SyncMode::kFlush;

    KVStore db(tmp.path, cfg);

    constexpr int kWriterThreads = 4;
    constexpr int kKeysPerWriter = 300;
    constexpr int kReaderThreads = 4;

    std::atomic<bool> writers_done{false};
    std::atomic<int> error_count{0};

    std::vector<std::thread> readers;
    for (int r = 0; r < kReaderThreads; ++r) {
        readers.emplace_back([&, r]() {
            try {
                int iter = 0;
                while (!writers_done.load(std::memory_order_acquire) || iter < 50) {
                    const std::string key = "w" + std::to_string(iter % kWriterThreads) +
                                            "_k" + std::to_string(iter % kKeysPerWriter);
                    auto val = db.get(key);
                    if (val.has_value()) {
                        // Value must be well-formed.
                        if (val->rfind("val_", 0) != 0) {
                            ++error_count;
                        }
                    }
                    if (iter % 25 == 0) {
                        auto scan = db.rangeScan("w0_k0", "w0_k20");
                        for (std::size_t i = 1; i < scan.size(); ++i) {
                            if (scan[i - 1].key >= scan[i].key) {
                                ++error_count;
                            }
                        }
                    }
                    ++iter;
                }
            } catch (...) {
                ++error_count;
            }
        });
    }

    std::vector<std::thread> writers;
    for (int w = 0; w < kWriterThreads; ++w) {
        writers.emplace_back([&, w]() {
            try {
                for (int k = 0; k < kKeysPerWriter; ++k) {
                    const std::string key = "w" + std::to_string(w) + "_k" + std::to_string(k);
                    db.put(key, "val_" + std::to_string(w) + "_" + std::to_string(k));
                    if (k % 50 == 0 && k > 0) {
                        db.remove("w" + std::to_string(w) + "_k" + std::to_string(k - 1));
                    }
                }
            } catch (...) {
                ++error_count;
            }
        });
    }

    for (auto& t : writers) {
        t.join();
    }
    writers_done.store(true, std::memory_order_release);
    for (auto& t : readers) {
        t.join();
    }

    ASSERT_EQ(error_count.load(), 0);

    // Verify exact final consistency across all written and deleted keys.
    for (int w = 0; w < kWriterThreads; ++w) {
        for (int k = 0; k < kKeysPerWriter; ++k) {
            const std::string key = "w" + std::to_string(w) + "_k" + std::to_string(k);
            const bool deleted = ((k + 1) % 50 == 0) && ((k + 1) < kKeysPerWriter);
            auto val = db.get(key);
            if (deleted) {
                ASSERT_FALSE(val.has_value());
            } else {
                ASSERT_TRUE(val.has_value());
                ASSERT_EQ(*val, "val_" + std::to_string(w) + "_" + std::to_string(k));
            }
        }
    }

    db.close();
}

int main() {
    return test::runAllTests("concurrency_test");
}
