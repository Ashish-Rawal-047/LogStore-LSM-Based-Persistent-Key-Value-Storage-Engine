#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#include "lsm/kvstore.h"

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Usage: lsm_crash_worker <db_dir> <mode> [signal_file]\n";
        return 2;
    }

    const std::filesystem::path db_dir = argv[1];
    const std::string mode = argv[2];
    const std::filesystem::path signal_file = argc >= 4 ? argv[3] : "";

    lsm::Config cfg;
    cfg.wal_sync_mode = lsm::SyncMode::kSync;
    cfg.memtable_flush_threshold_bytes = 2048;
    cfg.compaction_sstable_threshold = 4;

    if (mode == "wal_wait_kill") {
        // Intentionally leak KVStore without calling close() so TerminateProcess / SIGKILL
        // simulates a real sudden OS-level process crash.
        auto* db = new lsm::KVStore(db_dir, cfg);
        db->put("A", "100");
        db->put("B", "200");
        db->put("C", "300");

        if (!signal_file.empty()) {
            std::ofstream sig(signal_file);
            sig << "READY\n";
            sig.flush();
        }
        // Spin until killed externally by the test harness.
        while (true) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    } else if (mode == "flush_and_abort") {
        auto* db = new lsm::KVStore(db_dir, cfg);
        for (int i = 0; i < 60; ++i) {
            db->put("k_" + std::to_string(i), std::string(40, 'x') + std::to_string(i));
        }
        db->flush();
        // Additional unflushed writes + tombstone in WAL only.
        db->put("k_0", "overwritten_in_wal");
        db->remove("k_1");
        db->put("extra", "999");

        // Immediate abnormal termination without destructors or close().
        std::_Exit(137);
    }

    return 1;
}
