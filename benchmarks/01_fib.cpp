// Benchmark 01: Recursive Fibonacci (Hand-written C++23 -O2, pure in-process timing)
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>

static std::int64_t fib(std::int64_t n) {
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
}

int main() {
    volatile std::int64_t arg = 30;
    volatile std::int64_t sink = fib(arg);
    double best_ms = 999999999.0;
    std::int64_t res = sink;
    for (int r = 0; r < 5; ++r) {
        const std::int64_t n = arg;
        const auto t0 = std::chrono::steady_clock::now();
        res = fib(n);
        const auto t1 = std::chrono::steady_clock::now();
        sink = res;
        const double dt = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (dt < best_ms) best_ms = dt;
    }
    std::cout << "RESULT: fib(30) = " << res << "\n";
    std::cout << std::fixed << std::setprecision(4) << "TIME_MS: " << best_ms << "\n";
    return 0;
}
