# Benchmark 05: Allocation & GC Throughput (Python 3, pure in-process timing)
import time

class Packet:
    __slots__ = ("id", "payload")
    def __init__(self, id_: int = 0, payload: int = 0) -> None:
        self.id = id_
        self.payload = payload

def process_batch(batch_id: int) -> int:
    items = [Packet(batch_id * 100 + i, i * 3) for i in range(100)]
    s = 0
    for item in items:
        s += item.payload
    return s

def run_bench() -> int:
    total = 0
    for b in range(500):
        total += process_batch(b)
    return total

def main() -> None:
    res = run_bench()
    best_ms = 999999999.0
    for _ in range(5):
        t0 = time.perf_counter()
        res = run_bench()
        dt = (time.perf_counter() - t0) * 1000.0
        if dt < best_ms:
            best_ms = dt
    print(f"RESULT: alloc_list = {res}")
    print(f"TIME_MS: {best_ms:.4f}")

if __name__ == "__main__":
    main()
