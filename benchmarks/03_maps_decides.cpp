// Benchmark 03: Maps + Failable Lookups (Hand-written C++23 -O2, pure in-process timing)
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

static std::optional<std::int64_t> lookup_bonus(const std::unordered_map<std::string, std::int64_t>& scores, const std::string& key) {
    auto it = scores.find(key);
    if (it == scores.end()) return std::nullopt;
    if (!(it->second > 10)) return std::nullopt;
    return it->second * 2;
}

static std::int64_t run_bench() {
    std::unordered_map<std::string, std::int64_t> scores;
    scores["k0"] = 0;
    std::vector<std::string> keys;
    keys.reserve(200);
    for (std::int64_t i = 0; i < 200; ++i) {
        std::string k = "k" + std::to_string(i);
        scores[k] = i;
        keys.push_back(std::move(k));
    }

    std::int64_t acc = 0;
    for (int round = 0; round < 100; ++round) {
        for (const auto& k : keys) {
            if (auto bonus = lookup_bonus(scores, k)) {
                acc += *bonus;
            }
        }
    }
    return acc;
}

int main() {
    volatile std::int64_t sink = run_bench();
    double best_ms = 999999999.0;
    std::int64_t res = sink;
    for (int r = 0; r < 5; ++r) {
        const auto t0 = std::chrono::steady_clock::now();
        res = run_bench();
        const auto t1 = std::chrono::steady_clock::now();
        sink = res;
        const double dt = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (dt < best_ms) best_ms = dt;
    }
    std::cout << "RESULT: maps_decides = " << res << "\n";
    std::cout << std::fixed << std::setprecision(4) << "TIME_MS: " << best_ms << "\n";
    return 0;
}
