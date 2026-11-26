#include "lsm/compaction.h"

#include <filesystem>

#include "lsm/kvstore.h"
#include "test_framework.h"

using namespace lsm;

TEST_CASE(compactor_merges_duplicates_and_preserves_tombstones_when_configured) {
    test::TempDir tmp("comp_sub");
    const auto sst1_path = tmp.path / "sst_000001.sst";
    const auto blm1_path = tmp.path / "sst_000001.bloom";
    const auto sst2_path = tmp.path / "sst_000002.sst";
    const auto blm2_path = tmp.path / "sst_000002.bloom";
    const auto out_path = tmp.path / "sst_000003.sst";
    const auto out_blm = tmp.path / "sst_000003.bloom";

    {
        SSTableBuilder b1(sst1_path, blm1_path, 1, 10, 0.01);
        b1.add("A", ValueEntry{"10", false, 1});
        b1.add("C", ValueEntry{"30", false, 2});
        b1.add("E", ValueEntry{"50", false, 3});
        b1.finish();
    }
    {
        SSTableBuilder b2(sst2_path, blm2_path, 2, 10, 0.01);
        b2.add("A", ValueEntry{"", true, 4});  // Tombstone shadows A -> 10
        b2.add("B", ValueEntry{"25", false, 5});
        b2.add("C", ValueEntry{"35", false, 6});
        b2.add("D", ValueEntry{"40", false, 7});
        b2.finish();
    }

    auto r1 = SSTableReader::open(sst1_path, blm1_path, 1);
    auto r2 = SSTableReader::open(sst2_path, blm2_path, 2);

    // Non-bottommost compaction must preserve tombstones.
    auto res = Compactor::compact({r1, r2}, out_path, out_blm, 3, 0.01, 16, false);
    ASSERT_EQ(res.metadata.record_count, 5ULL);

    auto out_reader = SSTableReader::open(out_path, out_blm, 3);
    auto a = out_reader->get("A", true, true);
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(a->is_tombstone);
    ASSERT_EQ(out_reader->get("B", true, true)->value, "25");
    ASSERT_EQ(out_reader->get("C", true, true)->value, "35");
    ASSERT_EQ(out_reader->get("D", true, true)->value, "40");
    ASSERT_EQ(out_reader->get("E", true, true)->value, "50");
}

TEST_CASE(kvstore_size_triggered_compaction_and_tombstone_semantics) {
    test::TempDir tmp("comp_kv");
    Config cfg;
    cfg.memtable_flush_threshold_bytes = 512;
    cfg.compaction_sstable_threshold = 4;
    cfg.enable_auto_compaction = true;
    cfg.wal_sync_mode = SyncMode::kFlush;

    {
        KVStore db(tmp.path, cfg);

        // Write enough batches to force multiple SSTables and trigger compaction.
        for (int i = 0; i < 60; ++i) {
            db.put("k_" + std::to_string(i), std::string(40, 'a') + std::to_string(i));
        }
        db.flush();

        // Overwrite and delete keys across newer SSTables.
        for (int i = 0; i < 20; ++i) {
            db.put("k_" + std::to_string(i), "updated_" + std::to_string(i));
        }
        db.flush();

        for (int i = 20; i < 40; ++i) {
            db.remove("k_" + std::to_string(i));
        }
        db.flush();

        for (int i = 60; i < 80; ++i) {
            db.put("k_" + std::to_string(i), "val_" + std::to_string(i));
        }
        db.flush();

        EngineStats st = db.stats();
        ASSERT_TRUE(st.compactions_completed >= 1);
        ASSERT_TRUE(db.sstableCount() < 4);

        // Verify no deleted keys were resurrected and updated keys hold newest values.
        for (int i = 0; i < 20; ++i) {
            auto v = db.get("k_" + std::to_string(i));
            ASSERT_TRUE(v.has_value());
            ASSERT_EQ(*v, "updated_" + std::to_string(i));
        }
        for (int i = 20; i < 40; ++i) {
            ASSERT_FALSE(db.get("k_" + std::to_string(i)).has_value());
        }
        for (int i = 40; i < 60; ++i) {
            auto v = db.get("k_" + std::to_string(i));
            ASSERT_TRUE(v.has_value());
        }
        for (int i = 60; i < 80; ++i) {
            auto v = db.get("k_" + std::to_string(i));
            ASSERT_TRUE(v.has_value());
            ASSERT_EQ(*v, "val_" + std::to_string(i));
        }
        db.close();
    }

    // Reopen and verify compacted state persists cleanly across restart.
    {
        KVStore db(tmp.path, cfg);
        for (int i = 0; i < 20; ++i) {
            ASSERT_EQ(*db.get("k_" + std::to_string(i)), "updated_" + std::to_string(i));
        }
        for (int i = 20; i < 40; ++i) {
            ASSERT_FALSE(db.get("k_" + std::to_string(i)).has_value());
        }
    }
}

TEST_CASE(tombstone_hides_older_sstable_even_without_compaction) {
    test::TempDir tmp("comp_tomb");
    Config cfg;
    cfg.enable_auto_compaction = false;
    cfg.wal_sync_mode = SyncMode::kFlush;

    KVStore db(tmp.path, cfg);
    db.put("A", "100");
    db.flush();
    db.put("B", "200");
    db.flush();
    db.remove("A");
    db.flush();

    ASSERT_EQ(db.sstableCount(), 3ULL);
    ASSERT_FALSE(db.get("A").has_value());
    ASSERT_EQ(*db.get("B"), "200");

    db.compact();
    ASSERT_EQ(db.sstableCount(), 1ULL);
    ASSERT_FALSE(db.get("A").has_value());
    ASSERT_EQ(*db.get("B"), "200");
}

int main() {
    return test::runAllTests("compaction_test");
}
