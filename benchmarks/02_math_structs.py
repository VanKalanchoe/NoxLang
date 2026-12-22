# Benchmark 02: Value Structs & Math Stdlib (Python 3, pure in-process timing)
import math
import time

class Vec2:
    __slots__ = ("x", "y")
    def __init__(self, x: float = 0.0, y: float = 0.0) -> None:
        self.x = x
        self.y = y
    def length(self) -> float:
        return math.sqrt(self.x * self.x + self.y * self.y)

def clamp(v: float, lo: float, hi: float) -> float:
    return lo if v < lo else (hi if v > hi else v)

def step_vec(pos: Vec2, vel: Vec2, dt: float) -> Vec2:
    nx = clamp(pos.x + vel.x * dt, -1000.0, 1000.0)
    ny = clamp(pos.y + vel.y * dt, -1000.0, 1000.0)
    return Vec2(pos.x + (nx - pos.x) * 0.5, pos.y + (ny - pos.y) * 0.5)

def run_bench() -> int:
    p = Vec2(1.0, 2.0)
    v = Vec2(3.5, -2.25)
    total = 0.0
    for _ in range(200000):
        p = step_vec(p, v, 0.016)
        total += p.length()
        if p.x > 50.0:
            v = Vec2(-v.x, v.y)
        if p.y < -50.0:
            v = Vec2(v.x, -v.y)
    return int(math.floor(total / 1000.0))

def main() -> None:
    res = run_bench()
    best_ms = 999999999.0
    for _ in range(5):
        t0 = time.perf_counter()
        res = run_bench()
        dt = (time.perf_counter() - t0) * 1000.0
        if dt < best_ms:
            best_ms = dt
    print(f"RESULT: math_structs = {res}")
    print(f"TIME_MS: {best_ms:.4f}")

if __name__ == "__main__":
    main()
