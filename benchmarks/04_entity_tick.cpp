// Benchmark 04: Gameplay Entity Tick (Hand-written C++23 -O2, pure in-process timing)
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <vector>

struct Damageable {
    virtual ~Damageable() = default;
    virtual void tick_damage(double dmg) = 0;
    virtual double get_health() const = 0;
};

struct Enemy : Damageable {
    double hp = 100.0;
    double armor = 0.2;

    Enemy(double h, double a) : hp(h), armor(a) {}

    void tick_damage(double dmg) override {
        const double reduced = dmg * (1.0 - armor);
        hp = std::clamp(hp - reduced, 0.0, 100.0);
    }

    double get_health() const override {
        return hp;
    }
};

static double apply_frame_tick(Damageable& target, double dmg) {
    target.tick_damage(dmg);
    return target.get_health();
}

static std::int64_t run_bench() {
    std::vector<std::shared_ptr<Enemy>> enemies;
    enemies.reserve(2000);
    for (int i = 0; i < 2000; ++i) {
        enemies.push_back(std::make_shared<Enemy>(100.0, 0.25));
    }

    double total_hp = 0.0;
    for (int frame = 0; frame < 20; ++frame) {
        for (const auto& e : enemies) {
            total_hp += apply_frame_tick(*e, 1.5);
        }
    }
    return static_cast<std::int64_t>(std::floor(total_hp / 1000.0));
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
    std::cout << "RESULT: entity_tick = " << res << "\n";
    std::cout << std::fixed << std::setprecision(4) << "TIME_MS: " << best_ms << "\n";
    return 0;
}
