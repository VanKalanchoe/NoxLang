# Benchmark 04: Gameplay Entity Tick (Python 3, pure in-process timing)
import math
import time

class Enemy:
    __slots__ = ("hp", "armor")
    def __init__(self, hp: float = 100.0, armor: float = 0.2) -> None:
        self.hp = hp
        self.armor = armor
    def tick_damage(self, dmg: float) -> None:
        reduced = dmg * (1.0 - self.armor)
        val = self.hp - reduced
        self.hp = 0.0 if val < 0.0 else (100.0 if val > 100.0 else val)
    def get_health(self) -> float:
        return self.hp

def apply_frame_tick(target: Enemy, dmg: float) -> float:
    target.tick_damage(dmg)
    return target.get_health()

def run_bench() -> int:
    enemies = [Enemy(100.0, 0.25) for _ in range(2000)]
    total_hp = 0.0
    for _ in range(20):
        for e in enemies:
            total_hp += apply_frame_tick(e, 1.5)
    return int(math.floor(total_hp / 1000.0))

def main() -> None:
    res = run_bench()
    best_ms = 999999999.0
    for _ in range(5):
        t0 = time.perf_counter()
        res = run_bench()
        dt = (time.perf_counter() - t0) * 1000.0
        if dt < best_ms:
            best_ms = dt
    print(f"RESULT: entity_tick = {res}")
    print(f"TIME_MS: {best_ms:.4f}")

if __name__ == "__main__":
    main()
