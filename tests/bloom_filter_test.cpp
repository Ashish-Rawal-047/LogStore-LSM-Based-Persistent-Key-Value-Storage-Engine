#include "lsm/bloom_filter.h"

#include <string>

#include "lsm/kvstore.h"
#include "test_framework.h"

using namespace lsm;

TEST_CASE(zero_false_negatives_and_bounded_false_positives) {
    constexpr std::size_t n = 10000;
    BloomFilter bf(n, 0.01);

    for (std::size_t i = 0; i < n; ++i) {
        bf.add("present_" + std::to_string(i));
    }

    for (std::size_t i = 0; i < n; ++i) {
        ASSERT_TRUE(bf.mayContain("present_" + std::to_string(i)));
    }

    std::size_t false_positives = 0;
    constexpr std::size_t probes = 10000;
    for (std::size_t i = 0; i < probes; ++i) {
        if (bf.mayContain("absent_" + std::to_string(i))) {
            ++false_positives;
        }
    }

    const double fp_rate = static_cast<double>(false_positives) / static_cast<double>(probes);
    ASSERT_TRUE(fp_rate < 0.03);
}

TEST_CASE(serialization_roundtrip_and_corruption_detection) {
    test::TempDir tmp("bloom_ser");
    const std::filesystem::path bloom_path = tmp.path / "test.bloom";

    BloomFilter bf(1000, 0.01);
    for (int i = 0; i < 500; ++i) {
        bf.add("key_" + std::to_string(i));
    }
    bf.saveToFile(bloom_path);

    BloomFilter loaded = BloomFilter::loadFromFile(bloom_path);
    ASSERT_EQ(loaded.bitCount(), bf.bitCount());
    ASSERT_EQ(loaded.hashCount(), bf.hashCount());
    for (int i = 0; i < 500; ++i) {
        ASSERT_TRUE(loaded.mayContain("key_" + std::to_string(i)));
    }

    // Corrupt last byte of serialized Bloom filter file.
    std::vector<std::uint8_t> raw = bf.serialize();
    raw.back() ^= 0xFFU;
    ASSERT_THROWS(BloomFilter::deserialize(raw.data(), raw.size()));
}

TEST_CASE(bloom_filter_skips_disk_reads_in_kvstore) {
    test::TempDir tmp("bloom_kv");
    Config cfg;
    cfg.memtable_flush_threshold_bytes = 512;
    cfg.enable_auto_compaction = false;
    cfg.wal_sync_mode = SyncMode::kFlush;
    cfg.bloom_false_positive_rate = 0.01;

    KVStore db(tmp.path, cfg);
    // Insert even keys so missing odd keys fall inside [min_key, max_key].
    for (int i = 0; i < 400; i += 2) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "k_%06d", i);
        db.put(buf, std::string(64, 'v'));
    }
    db.flush();
    ASSERT_TRUE(db.sstableCount() >= 1);

    db.resetReadStats();
    db.setBloomFiltersEnabled(false);
    for (int i = 1; i < 400; i += 2) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "k_%06d", i);
        ASSERT_FALSE(db.get(buf).has_value());
    }
    EngineStats off_stats = db.stats();

    db.resetReadStats();
    db.setBloomFiltersEnabled(true);
    for (int i = 1; i < 400; i += 2) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "k_%06d", i);
        ASSERT_FALSE(db.get(buf).has_value());
    }
    EngineStats on_stats = db.stats();

    ASSERT_TRUE(off_stats.sstable_disk_lookups > 0);
    ASSERT_TRUE(on_stats.bloom_rejects > 0);
    ASSERT_TRUE(on_stats.sstable_disk_lookups < off_stats.sstable_disk_lookups / 10);
}

int main() {
    return test::runAllTests("bloom_filter_test");
}
