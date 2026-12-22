# Benchmark 03: Maps + Failable Lookups (Python 3, pure in-process timing)
import time

def lookup_bonus(scores: dict[str, int], key: str) -> int | None:
    v = scores.get(key)
    if v is None or v <= 10:
        return None
    return v * 2

def run_bench() -> int:
    scores: dict[str, int] = {"k0": 0}
    keys: list[str] = []
    for i in range(200):
        k = f"k{i}"
        scores[k] = i
        keys.append(k)

    acc = 0
    for _ in range(100):
        for k in keys:
            bonus = lookup_bonus(scores, k)
            if bonus is not None:
                acc += bonus
    return acc

def main() -> None:
    res = run_bench()
    best_ms = 999999999.0
    for _ in range(5):
        t0 = time.perf_counter()
        res = run_bench()
        dt = (time.perf_counter() - t0) * 1000.0
        if dt < best_ms:
            best_ms = dt
    print(f"RESULT: maps_decides = {res}")
    print(f"TIME_MS: {best_ms:.4f}")

if __name__ == "__main__":
    main()
