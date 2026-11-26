#include "lsm/kvstore.h"

#include <string>
#include <vector>

#include "test_framework.h"

using namespace lsm;

TEST_CASE(basic_crud_operations) {
    test::TempDir tmp("int_crud");
    Config cfg;
    cfg.wal_sync_mode = SyncMode::kFlush;

    KVStore db(tmp.path, cfg);

    ASSERT_FALSE(db.get("missing").has_value());
    db.remove("nonexistent");
    ASSERT_FALSE(db.get("nonexistent").has_value());

    db.put("alice", "100");
    ASSERT_EQ(*db.get("alice"), "100");

    db.put("alice", "150");
    ASSERT_EQ(*db.get("alice"), "150");

    db.remove("alice");
    ASSERT_FALSE(db.get("alice").has_value());
}

TEST_CASE(full_lifecycle_put_wal_flush_restart_scan_delete_compact) {
    test::TempDir tmp("int_lifecycle");
    Config cfg;
    cfg.memtable_flush_threshold_bytes = 512;
    cfg.compaction_sstable_threshold = 4;
    cfg.enable_auto_compaction = false;
    cfg.wal_sync_mode = SyncMode::kSync;

    // Phase 1: Write, flush to SSTables, leave some writes only in WAL, then close.
    {
        KVStore db(tmp.path, cfg);
        db.put("apple", "1");
        db.put("banana", "2");
        db.put("cat", "3");
        db.flush();

        db.put("banana", "22");
        db.put("dog", "4");
        db.remove("cat");
        db.flush();

        // Unflushed WAL-only writes.
        db.put("elephant", "5");
        db.remove("apple");
        db.close();
    }

    // Phase 2: Restart, verify WAL replay + SSTable reads + rangeScan, then compact.
    {
        KVStore db(tmp.path, cfg);
        ASSERT_FALSE(db.get("apple").has_value());
        ASSERT_EQ(*db.get("banana"), "22");
        ASSERT_FALSE(db.get("cat").has_value());
        ASSERT_EQ(*db.get("dog"), "4");
        ASSERT_EQ(*db.get("elephant"), "5");

        auto scan = db.rangeScan("a", "z");
        ASSERT_EQ(scan.size(), 3ULL);
        ASSERT_EQ(scan[0], (KeyValue{"banana", "22"}));
        ASSERT_EQ(scan[1], (KeyValue{"dog", "4"}));
        ASSERT_EQ(scan[2], (KeyValue{"elephant", "5"}));

        db.flush();
        db.compact();
        ASSERT_EQ(db.sstableCount(), 1ULL);
        db.close();
    }

    // Phase 3: Restart again after compaction and re-verify everything.
    {
        KVStore db(tmp.path, cfg);
        ASSERT_EQ(db.sstableCount(), 1ULL);
        ASSERT_FALSE(db.get("apple").has_value());
        ASSERT_EQ(*db.get("banana"), "22");
        ASSERT_FALSE(db.get("cat").has_value());
        ASSERT_EQ(*db.get("dog"), "4");
        ASSERT_EQ(*db.get("elephant"), "5");

        auto scan = db.rangeScan("banana", "dog");
        ASSERT_EQ(scan.size(), 2ULL);
        ASSERT_EQ(scan[0], (KeyValue{"banana", "22"}));
        ASSERT_EQ(scan[1], (KeyValue{"dog", "4"}));
    }
}

int main() {
    return test::runAllTests("integration_test");
}
