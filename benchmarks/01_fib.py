# Benchmark 01: Recursive Fibonacci (Python 3, pure in-process timing)
import time

def fib(n: int) -> int:
    if n <= 1:
        return n
    return fib(n - 1) + fib(n - 2)

def main() -> None:
    res = fib(30)
    best_ms = 999999999.0
    for _ in range(5):
        t0 = time.perf_counter()
        res = fib(30)
        dt = (time.perf_counter() - t0) * 1000.0
        if dt < best_ms:
            best_ms = dt
    print(f"RESULT: fib(30) = {res}")
    print(f"TIME_MS: {best_ms:.4f}")

if __name__ == "__main__":
    main()
