#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "benchmark_utils.h"
#include "lsm/kvstore.h"

using namespace lsm;
using namespace lsm::bench;

namespace {

struct ScalingRow {
    std::string label;
    std::size_t ops = 0;
    double write_ops_per_sec = 0.0;
    LatencySummary get_latency;
    double write_amp = 0.0;
    std::uint64_t logical_bytes = 0;
    std::uint64_t physical_bytes = 0;
    std::size_t sstables = 0;
};

ScalingRow runScalingBenchmark(const std::filesystem::path& base_dir,
                               const std::string& label,
                               std::size_t num_writes,
                               std::size_t read_samples) {
    const std::filesystem::path db_dir = base_dir / ("scale_" + label);
    std::filesystem::remove_all(db_dir);

    Config cfg;
    cfg.memtable_flush_threshold_bytes = 4 * 1024 * 1024;  // 4 MiB
    cfg.compaction_sstable_threshold = 4;
    cfg.enable_auto_compaction = true;
    cfg.enable_bloom_filters = true;
    cfg.wal_sync_mode = SyncMode::kNone;

    KVStore db(db_dir, cfg);

    // Pre-generate keys/values so string formatting isn't billed to storage throughput.
    // To stay memory-lean for 1M+, generate keys in a small reusable pattern or on the fly
    // with fast fixed-buffer formatting.
    const std::string fixed_pad(56, 'x');
    auto t_start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < num_writes; ++i) {
        char kbuf[24];
        std::snprintf(kbuf, sizeof(kbuf), "k%010zu", i);
        db.put(kbuf, fixed_pad);
    }
    db.flush();
    auto t_end = std::chrono::steady_clock::now();

    const double write_secs =
        std::chrono::duration<double>(t_end - t_start).count();

    std::mt19937_64 rng(42);
    std::uniform_int_distribution<std::size_t> dist(0, num_writes - 1);

    std::vector<double> latencies;
    latencies.reserve(read_samples);
    std::size_t hits = 0;

    for (std::size_t i = 0; i < read_samples; ++i) {
        char kbuf[24];
        std::snprintf(kbuf, sizeof(kbuf), "k%010zu", dist(rng));
        auto g0 = std::chrono::steady_clock::now();
        auto val = db.get(kbuf);
        auto g1 = std::chrono::steady_clock::now();
        if (val.has_value()) {
            ++hits;
        }
        latencies.push_back(
            std::chrono::duration<double, std::micro>(g1 - g0).count());
    }

    if (hits != read_samples) {
        std::cerr << "Warning: missed keys in scaling read check (" << hits << "/"
                  << read_samples << ")\n";
    }

    EngineStats st = db.stats();
    db.close();
    std::filesystem::remove_all(db_dir);

    ScalingRow row;
    row.label = label;
    row.ops = num_writes;
    row.write_ops_per_sec = static_cast<double>(num_writes) / write_secs;
    row.get_latency = computeLatencies(latencies);
    row.write_amp = st.writeAmplification();
    row.logical_bytes = st.logical_bytes_written;
    row.physical_bytes = st.physical_bytes_written;
    row.sstables = st.current_sstable_count;
    return row;
}

void runBloomComparison(const std::filesystem::path& base_dir,
                        std::ofstream* csv) {
    const std::filesystem::path db_dir = base_dir / "bloom_cmp";
    std::filesystem::remove_all(db_dir);

    Config cfg;
    cfg.memtable_flush_threshold_bytes = 256 * 1024;  // Force multiple SSTables
    cfg.enable_auto_compaction = false;
    cfg.wal_sync_mode = SyncMode::kNone;
    cfg.bloom_false_positive_rate = 0.01;

    constexpr std::size_t kNumKeys = 100000;
    constexpr std::size_t kQueries = 20000;

    KVStore db(db_dir, cfg);
    // Insert even keys (0, 2, 4, ...) so odd negative keys fall inside [min_key, max_key].
    const std::string payload(64, 'b');
    for (std::size_t i = 0; i < kNumKeys; ++i) {
        char kbuf[24];
        std::snprintf(kbuf, sizeof(kbuf), "k%010zu", i * 2);
        db.put(kbuf, payload);
    }
    db.flush();

    std::mt19937_64 rng(123);
    std::uniform_int_distribution<std::size_t> dist(0, kNumKeys - 1);
    std::vector<std::string> missing_keys;
    missing_keys.reserve(kQueries);
    for (std::size_t i = 0; i < kQueries; ++i) {
        char kbuf[24];
        std::snprintf(kbuf, sizeof(kbuf), "k%010zu", dist(rng) * 2 + 1);
        missing_keys.emplace_back(kbuf);
    }

    auto measure = [&](bool bloom_on) {
        db.setBloomFiltersEnabled(bloom_on);
        db.resetReadStats();
        std::vector<double> lat;
        lat.reserve(kQueries);
        for (const auto& k : missing_keys) {
            auto t0 = std::chrono::steady_clock::now();
            auto res = db.get(k);
            auto t1 = std::chrono::steady_clock::now();
            if (res.has_value()) {
                std::cerr << "Unexpected hit on negative lookup!\n";
            }
            lat.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
        }
        return std::pair{computeLatencies(lat), db.stats()};
    };

    auto [off_lat, off_stats] = measure(false);
    auto [on_lat, on_stats] = measure(true);

    std::cout << "\n=== Bloom Filter Comparison (" << kQueries << " negative lookups across "
              << db.sstableCount() << " SSTables) ===\n";
    std::cout << std::left << std::setw(18) << "Configuration"
              << std::right << std::setw(12) << "p50 (us)"
              << std::setw(12) << "p95 (us)"
              << std::setw(12) << "p99 (us)"
              << std::setw(15) << "Disk Lookups"
              << std::setw(15) << "Bloom Rejects" << "\n";
    std::cout << std::string(84, '-') << "\n";

    std::cout << std::left << std::setw(18) << "Bloom Filter OFF"
              << std::right << std::fixed << std::setprecision(2)
              << std::setw(12) << off_lat.p50_us
              << std::setw(12) << off_lat.p95_us
              << std::setw(12) << off_lat.p99_us
              << std::setw(15) << off_stats.sstable_disk_lookups
              << std::setw(15) << off_stats.bloom_rejects << "\n";

    std::cout << std::left << std::setw(18) << "Bloom Filter ON"
              << std::right << std::fixed << std::setprecision(2)
              << std::setw(12) << on_lat.p50_us
              << std::setw(12) << on_lat.p95_us
              << std::setw(12) << on_lat.p99_us
              << std::setw(15) << on_stats.sstable_disk_lookups
              << std::setw(15) << on_stats.bloom_rejects << "\n";

    if (csv && csv->is_open()) {
        *csv << "bloom_off," << kQueries << ",0," << off_lat.p50_us << ","
             << off_lat.p95_us << "," << off_lat.p99_us << ","
             << off_stats.sstable_disk_lookups << ",0\n";
        *csv << "bloom_on," << kQueries << ",0," << on_lat.p50_us << ","
             << on_lat.p95_us << "," << on_lat.p99_us << ","
             << on_stats.sstable_disk_lookups << ",0\n";
    }

    db.close();
    std::filesystem::remove_all(db_dir);
}

void runCompactionComparison(const std::filesystem::path& base_dir,
                             std::ofstream* csv) {
    const std::filesystem::path db_dir = base_dir / "compact_cmp";
    std::filesystem::remove_all(db_dir);

    Config cfg;
    cfg.memtable_flush_threshold_bytes = 256 * 1024;
    cfg.enable_auto_compaction = false;
    cfg.wal_sync_mode = SyncMode::kNone;
    cfg.enable_bloom_filters = true;

    constexpr std::size_t kDistinctKeys = 50000;
    constexpr std::size_t kTotalWrites = 120000;
    constexpr std::size_t kQueries = 20000;

    KVStore db(db_dir, cfg);
    std::mt19937_64 pop_rng(555);
    std::vector<std::size_t> initial_keys(kDistinctKeys);
    for (std::size_t i = 0; i < kDistinctKeys; ++i) {
        initial_keys[i] = i;
    }
    std::shuffle(initial_keys.begin(), initial_keys.end(), pop_rng);

    std::uniform_int_distribution<std::size_t> dist(0, kDistinctKeys - 1);
    const std::string payload(64, 'c');
    for (std::size_t idx : initial_keys) {
        char kbuf[24];
        std::snprintf(kbuf, sizeof(kbuf), "k%010zu", idx);
        db.put(kbuf, payload);
    }
    for (std::size_t i = kDistinctKeys; i < kTotalWrites; ++i) {
        char kbuf[24];
        std::snprintf(kbuf, sizeof(kbuf), "k%010zu", dist(pop_rng));
        db.put(kbuf, payload);
    }
    db.flush();

    std::mt19937_64 rng(999);
    std::vector<std::string> probe_keys;
    probe_keys.reserve(kQueries);
    for (std::size_t i = 0; i < kQueries; ++i) {
        char kbuf[24];
        std::snprintf(kbuf, sizeof(kbuf), "k%010zu", dist(rng));
        probe_keys.emplace_back(kbuf);
    }

    auto measure = [&]() {
        db.resetReadStats();
        std::vector<double> lat;
        lat.reserve(kQueries);
        for (const auto& k : probe_keys) {
            auto t0 = std::chrono::steady_clock::now();
            auto res = db.get(k);
            auto t1 = std::chrono::steady_clock::now();
            if (!res.has_value()) {
                std::cerr << "Unexpected miss in compaction read benchmark!\n";
            }
            lat.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
        }
        return std::pair{computeLatencies(lat), db.stats()};
    };

    const std::size_t sstables_before = db.sstableCount();
    auto [before_lat, before_stats] = measure();

    auto c0 = std::chrono::steady_clock::now();
    db.compact();
    auto c1 = std::chrono::steady_clock::now();
    const double compact_ms = std::chrono::duration<double, std::milli>(c1 - c0).count();

    const std::size_t sstables_after = db.sstableCount();
    auto [after_lat, after_stats] = measure();

    std::cout << "\n=== Compaction Comparison (compaction took "
              << std::fixed << std::setprecision(1) << compact_ms << " ms) ===\n";
    std::cout << std::left << std::setw(22) << "Metric"
              << std::right << std::setw(16) << "Before"
              << std::setw(16) << "After" << "\n";
    std::cout << std::string(54, '-') << "\n";
    std::cout << std::left << std::setw(22) << "SSTables"
              << std::right << std::setw(16) << sstables_before
              << std::setw(16) << sstables_after << "\n";
    const double probes_before = before_stats.total_gets == 0 ? 0.0 :
        static_cast<double>(before_stats.bloom_checks) / static_cast<double>(before_stats.total_gets);
    const double probes_after = after_stats.total_gets == 0 ? 0.0 :
        static_cast<double>(after_stats.bloom_checks) / static_cast<double>(after_stats.total_gets);
    std::cout << std::left << std::setw(22) << "SSTable Probes/GET"
              << std::right << std::fixed << std::setprecision(2)
              << std::setw(16) << probes_before
              << std::setw(16) << probes_after << "\n";
    std::cout << std::left << std::setw(22) << "Read Amp (Disk/GET)"
              << std::right << std::fixed << std::setprecision(3)
              << std::setw(16) << before_stats.readAmplification()
              << std::setw(16) << after_stats.readAmplification() << "\n";
    std::cout << std::left << std::setw(22) << "p50 GET (us)"
              << std::right << std::fixed << std::setprecision(2)
              << std::setw(16) << before_lat.p50_us
              << std::setw(16) << after_lat.p50_us << "\n";
    std::cout << std::left << std::setw(22) << "p95 GET (us)"
              << std::right << std::fixed << std::setprecision(2)
              << std::setw(16) << before_lat.p95_us
              << std::setw(16) << after_lat.p95_us << "\n";
    std::cout << std::left << std::setw(22) << "p99 GET (us)"
              << std::right << std::fixed << std::setprecision(2)
              << std::setw(16) << before_lat.p99_us
              << std::setw(16) << after_lat.p99_us << "\n";

    if (csv && csv->is_open()) {
        *csv << "compaction_before," << kQueries << ",0," << before_lat.p50_us << ","
             << before_lat.p95_us << "," << before_lat.p99_us << ","
             << before_stats.sstable_disk_lookups << ","
             << before_stats.writeAmplification() << "\n";
        *csv << "compaction_after," << kQueries << ",0," << after_lat.p50_us << ","
             << after_lat.p95_us << "," << after_lat.p99_us << ","
             << after_stats.sstable_disk_lookups << ","
             << after_stats.writeAmplification() << "\n";
    }

    db.close();
    std::filesystem::remove_all(db_dir);
}

void runMixedWorkload(const std::filesystem::path& base_dir,
                      std::ofstream* csv) {
    const std::filesystem::path db_dir = base_dir / "mixed_100k";
    std::filesystem::remove_all(db_dir);

    Config cfg;
    cfg.memtable_flush_threshold_bytes = 2 * 1024 * 1024;
    cfg.compaction_sstable_threshold = 4;
    cfg.enable_auto_compaction = true;
    cfg.wal_sync_mode = SyncMode::kNone;

    KVStore db(db_dir, cfg);
    constexpr std::size_t kTotalOps = 100000;
    constexpr std::size_t kKeySpace = 50000;
    const std::string payload(64, 'm');

    std::mt19937_64 rng(777);
    std::uniform_int_distribution<std::size_t> key_dist(0, kKeySpace - 1);
    std::uniform_int_distribution<int> op_dist(0, 99);

    std::vector<double> get_latencies;
    get_latencies.reserve(25000);

    auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < kTotalOps; ++i) {
        char kbuf[24];
        std::snprintf(kbuf, sizeof(kbuf), "k%010zu", key_dist(rng));
        const int r = op_dist(rng);
        if (r < 70) {
            db.put(kbuf, payload);
        } else if (r < 90) {
            auto g0 = std::chrono::steady_clock::now();
            (void)db.get(kbuf);
            auto g1 = std::chrono::steady_clock::now();
            get_latencies.push_back(
                std::chrono::duration<double, std::micro>(g1 - g0).count());
        } else {
            db.remove(kbuf);
        }
    }
    db.flush();
    auto t1 = std::chrono::steady_clock::now();

    const double secs = std::chrono::duration<double>(t1 - t0).count();
    const double ops_per_sec = static_cast<double>(kTotalOps) / secs;
    const LatencySummary lat = computeLatencies(get_latencies);
    const EngineStats st = db.stats();

    std::cout << "\n=== Mixed Workload (70% PUT / 20% GET / 10% DELETE, "
              << kTotalOps << " ops) ===\n";
    std::cout << "Throughput:          " << std::fixed << std::setprecision(0)
              << ops_per_sec << " ops/sec\n";
    std::cout << "GET Latency (p50):   " << std::setprecision(2) << lat.p50_us << " us\n";
    std::cout << "GET Latency (p95):   " << lat.p95_us << " us\n";
    std::cout << "GET Latency (p99):   " << lat.p99_us << " us\n";
    std::cout << "Write Amplification: " << std::setprecision(2)
              << st.writeAmplification() << "x (logical=" << st.logical_bytes_written
              << " B, physical=" << st.physical_bytes_written << " B)\n";

    if (csv && csv->is_open()) {
        *csv << "mixed_70_20_10," << kTotalOps << "," << ops_per_sec << ","
             << lat.p50_us << "," << lat.p95_us << "," << lat.p99_us << ","
             << st.sstable_disk_lookups << "," << st.writeAmplification() << "\n";
    }

    db.close();
    std::filesystem::remove_all(db_dir);
}

}  // namespace

int main(int argc, char** argv) {
    bool include_5m = false;
    std::filesystem::path csv_path = "benchmark_results.csv";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--5m") {
            include_5m = true;
        } else if (arg == "--csv" && i + 1 < argc) {
            csv_path = argv[++i];
        }
    }

    const std::filesystem::path bench_dir =
        std::filesystem::temp_directory_path() / "lsm_lite_bench_workspace";
    std::filesystem::remove_all(bench_dir);
    std::filesystem::create_directories(bench_dir);

    std::ofstream csv(csv_path);
    if (csv.is_open()) {
        csv << "workload,ops,throughput_ops_sec,p50_us,p95_us,p99_us,disk_lookups,write_amp\n";
    }

    std::vector<std::pair<std::string, std::size_t>> datasets = {
        {"100K", 100000},
        {"500K", 500000},
        {"1M", 1000000},
    };
    if (include_5m) {
        datasets.emplace_back("5M", 5000000);
    }

    std::cout << "LSM-Lite Benchmark Suite\n";
    std::cout << "Configuration: 64-byte values, 4 MiB MemTable, compaction threshold=4, "
              << "Bloom FP=1%, WAL SyncMode=kNone\n\n";

    std::cout << "=== Dataset Scaling (Sequential Writes + 20,000 Random GETs) ===\n";
    std::cout << std::left << std::setw(10) << "Dataset"
              << std::right << std::setw(15) << "Write Ops/s"
              << std::setw(12) << "p50 (us)"
              << std::setw(12) << "p95 (us)"
              << std::setw(12) << "p99 (us)"
              << std::setw(12) << "Write Amp"
              << std::setw(12) << "SSTables" << "\n";
    std::cout << std::string(85, '-') << "\n";

    for (const auto& [label, count] : datasets) {
        ScalingRow row = runScalingBenchmark(bench_dir, label, count, 20000);
        std::cout << std::left << std::setw(10) << row.label
                  << std::right << std::fixed << std::setprecision(0)
                  << std::setw(15) << row.write_ops_per_sec
                  << std::setprecision(2)
                  << std::setw(12) << row.get_latency.p50_us
                  << std::setw(12) << row.get_latency.p95_us
                  << std::setw(12) << row.get_latency.p99_us
                  << std::setw(11) << row.write_amp << "x"
                  << std::setw(12) << row.sstables << "\n";

        if (csv.is_open()) {
            csv << "scale_" << row.label << "," << row.ops << ","
                << row.write_ops_per_sec << "," << row.get_latency.p50_us << ","
                << row.get_latency.p95_us << "," << row.get_latency.p99_us << ",0,"
                << row.write_amp << "\n";
        }
    }

    runBloomComparison(bench_dir, &csv);
    runCompactionComparison(bench_dir, &csv);
    runMixedWorkload(bench_dir, &csv);

    std::filesystem::remove_all(bench_dir);
    std::cout << "\nCSV summary written to: " << csv_path.string() << "\n";
    return 0;
}
