// Benchmark 02: Value Structs & Math Stdlib (Hand-written C++23 -O2, pure in-process timing)
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>

struct Vec2 {
    double x = 0.0;
    double y = 0.0;

    double length() const {
        return std::sqrt(x * x + y * y);
    }
};

static Vec2 step_vec(Vec2 pos, Vec2 vel, double dt) {
    const double nx = std::clamp(pos.x + vel.x * dt, -1000.0, 1000.0);
    const double ny = std::clamp(pos.y + vel.y * dt, -1000.0, 1000.0);
    return Vec2{pos.x + (nx - pos.x) * 0.5, pos.y + (ny - pos.y) * 0.5};
}

static std::int64_t run_bench(std::int64_t steps) {
    Vec2 p{1.0, 2.0};
    Vec2 v{3.5, -2.25};
    double total = 0.0;
    for (std::int64_t i = 0; i < steps; ++i) {
        p = step_vec(p, v, 0.016);
        total += p.length();
        if (p.x > 50.0) v = Vec2{-v.x, v.y};
        if (p.y < -50.0) v = Vec2{v.x, -v.y};
    }
    return static_cast<std::int64_t>(std::floor(total / 1000.0));
}

int main() {
    volatile std::int64_t steps_v = 200000;
    volatile std::int64_t sink = run_bench(steps_v);
    double best_ms = 999999999.0;
    std::int64_t res = sink;
    for (int r = 0; r < 5; ++r) {
        const std::int64_t steps = steps_v;
        const auto t0 = std::chrono::steady_clock::now();
        res = run_bench(steps);
        const auto t1 = std::chrono::steady_clock::now();
        sink = res;
        const double dt = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (dt < best_ms) best_ms = dt;
    }
    std::cout << "RESULT: math_structs = " << res << "\n";
    std::cout << std::fixed << std::setprecision(4) << "TIME_MS: " << best_ms << "\n";
    return 0;
}
