// Benchmark 05: Allocation Throughput (Hand-written C++23 -O2, pure in-process timing)
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <vector>

struct Packet {
    std::int64_t id = 0;
    std::int64_t payload = 0;
    Packet(std::int64_t i, std::int64_t p) : id(i), payload(p) {}
};

static std::int64_t process_batch(std::int64_t batch_id) {
    std::vector<std::shared_ptr<Packet>> items;
    items.reserve(100);
    for (std::int64_t i = 0; i < 100; ++i) {
        items.push_back(std::make_shared<Packet>(batch_id * 100 + i, i * 3));
    }
    std::int64_t sum = 0;
    for (const auto& item : items) {
        sum += item->payload;
    }
    return sum;
}

static std::int64_t run_bench() {
    std::int64_t total = 0;
    for (std::int64_t b = 0; b < 500; ++b) {
        total += process_batch(b);
    }
    return total;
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
    std::cout << "RESULT: alloc_list = " << res << "\n";
    std::cout << std::fixed << std::setprecision(4) << "TIME_MS: " << best_ms << "\n";
    return 0;
}
