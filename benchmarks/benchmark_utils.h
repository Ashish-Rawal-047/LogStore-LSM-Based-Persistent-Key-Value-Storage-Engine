#pragma once

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

namespace lsm::bench {

struct LatencySummary {
    double p50_us = 0.0;
    double p95_us = 0.0;
    double p99_us = 0.0;
    double mean_us = 0.0;
};

inline LatencySummary computeLatencies(std::vector<double>& samples_us) {
    LatencySummary summary;
    if (samples_us.empty()) {
        return summary;
    }
    std::sort(samples_us.begin(), samples_us.end());
    double sum = 0.0;
    for (double v : samples_us) {
        sum += v;
    }
    summary.mean_us = sum / static_cast<double>(samples_us.size());

    auto percentile = [&](double p) -> double {
        const double idx = p * static_cast<double>(samples_us.size() - 1);
        const std::size_t lo = static_cast<std::size_t>(idx);
        const std::size_t hi = std::min(lo + 1, samples_us.size() - 1);
        const double frac = idx - static_cast<double>(lo);
        return samples_us[lo] * (1.0 - frac) + samples_us[hi] * frac;
    };

    summary.p50_us = percentile(0.50);
    summary.p95_us = percentile(0.95);
    summary.p99_us = percentile(0.99);
    return summary;
}

inline std::string makeKey(std::size_t idx) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "key_%010zu", idx);
    return std::string(buf);
}

inline std::string makeValue(std::size_t idx, std::size_t value_bytes = 64) {
    std::string val = "val_" + std::to_string(idx) + "_";
    if (val.size() < value_bytes) {
        val.append(value_bytes - val.size(), static_cast<char>('a' + (idx % 26)));
    }
    return val;
}

}  // namespace lsm::bench
