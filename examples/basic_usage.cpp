#include <filesystem>
#include <iostream>

#include "lsm/kvstore.h"

int main() {
    const std::filesystem::path db_dir = "./example_db";
    std::filesystem::remove_all(db_dir);

    lsm::Config config;
    config.memtable_flush_threshold_bytes = 64 * 1024;
    config.wal_sync_mode = lsm::SyncMode::kFlush;

    {
        lsm::KVStore db(db_dir, config);

        db.put("alice", "100");
        db.put("bob", "200");
        db.put("charlie", "300");
        db.put("dave", "400");

        if (auto value = db.get("alice")) {
            std::cout << "alice -> " << *value << "\n";
        }

        db.remove("alice");
        if (!db.get("alice").has_value()) {
            std::cout << "alice -> NOT_FOUND (deleted)\n";
        }

        std::cout << "Range scan [bob, dave]:\n";
        for (const auto& kv : db.rangeScan("bob", "dave")) {
            std::cout << "  " << kv.key << " -> " << kv.value << "\n";
        }

        db.flush();
        db.close();
    }

    // Reopen to verify persistence across restarts.
    {
        lsm::KVStore db(db_dir, config);
        auto bob = db.get("bob");
        auto alice = db.get("alice");
        std::cout << "After restart: bob=" << (bob ? *bob : "NOT_FOUND")
                  << ", alice=" << (alice ? *alice : "NOT_FOUND") << "\n";
    }

    std::filesystem::remove_all(db_dir);
    return 0;
}
