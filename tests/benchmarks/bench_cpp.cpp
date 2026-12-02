// Equivalent C++23 reference benchmark for tests/benchmarks/bench_loop.lang
// and tests/benchmarks/bench_calls.lang.
// Build & run: g++ -std=c++23 -O2 tests/benchmarks/bench_cpp.cpp -o bench_cpp && ./bench_cpp

#include <cassert>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <utility>

struct Point {
    int64_t x;
    int64_t y;
};

__attribute__((noinline))
static std::pair<int64_t, int64_t> run_bench_loop(int64_t limit) {
    int64_t count = 0;
    int64_t sum = 0;
    for (int64_t n = 2; n < limit; ++n) {
        int64_t is_prime = 1;
        int64_t d = 2;
        while (is_prime == 1 && d * d < n + 1) {
            int64_t m = d * d;
            while (m < n) m += d;
            if (m == n) is_prime = 0;
            d += 1;
        }
        if (is_prime == 1) {
            count += 1;
            sum += n;
        }
    }
    return {count, sum};
}

__attribute__((noinline))
static int64_t square_fn(int64_t x) { return x * x; }

__attribute__((noinline))
static int64_t norm2_fn(Point pt) { return square_fn(pt.x) + square_fn(pt.y); }

__attribute__((noinline))
static int64_t inc_fn(int64_t x) { return x + 1; }

__attribute__((noinline))
static int64_t dbl_fn(int64_t x) { return x * 2; }

__attribute__((noinline))
static int64_t apply_twice_fn(int64_t (*fn)(int64_t), int64_t val) { return fn(fn(val)); }

__attribute__((noinline))
static int64_t fib_step(int64_t n) {
    if (n < 2) return n;
    return fib_step(n - 1) + fib_step(n - 2);
}

__attribute__((noinline))
static std::pair<int64_t, int64_t> run_bench_calls() {
    int64_t acc = 0;
    for (int64_t i = 1; i < 11; ++i) {
        int64_t v1 = norm2_fn({i, i + 1});
        int64_t v2 = apply_twice_fn(inc_fn, i);
        int64_t v3 = apply_twice_fn(dbl_fn, i);
        acc += v1 + v2 + v3;
    }
    int64_t f10 = fib_step(10);
    return {acc, f10};
}

int main() {
    auto [c, s] = run_bench_loop(41);
    assert(c == 12 && s == 197);
    auto [acc, f10] = run_bench_calls();
    assert(acc == 1185 && f10 == 55);

    constexpr int N = 100000;
    volatile int64_t sink = 0;

    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < N; ++i) {
        auto r = run_bench_loop(41);
        sink += r.first + r.second;
    }
    auto t1 = std::chrono::steady_clock::now();
    double loop_us = std::chrono::duration<double, std::micro>(t1 - t0).count() / N;

    auto t2 = std::chrono::steady_clock::now();
    for (int i = 0; i < N; ++i) {
        auto r = run_bench_calls();
        sink += r.first + r.second;
    }
    auto t3 = std::chrono::steady_clock::now();
    double calls_us = std::chrono::duration<double, std::micro>(t3 - t2).count() / N;

    std::cout << "C++ -O2 bench_loop  per-run: " << loop_us  << " us (" << loop_us / 1000.0  << " ms)\n";
    std::cout << "C++ -O2 bench_calls per-run: " << calls_us << " us (" << calls_us / 1000.0 << " ms)\n";
    return 0;
}
