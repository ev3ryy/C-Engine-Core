#ifndef TESTS_BENCH_BENCH_H
#define TESTS_BENCH_BENCH_H

/* Benchmark helper: monotonic clock, warmup pass, median of N
   reps, ns/op printed against the the performance reference reference value.
   A run fails only at more than twice the threshold: the document calls those
   numbers reference points, not promises. Outside the core line budget. */

#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

#include "base/types.h"

typedef void (*BenchFn)(void* arg, usize iters);

static inline u64 bench_now_ns(void) {
    static LARGE_INTEGER freq;
    static b32 have_freq;
    if (!have_freq) {
        QueryPerformanceFrequency(&freq);
        have_freq = 1;
    }
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    /* Split the multiply through the divisor: q * 1e9 overflows after ~15
       minutes of uptime at a 10 MHz counter. */
    const u64 q = (u64)c.QuadPart;
    const u64 f = (u64)freq.QuadPart;
    return (q / f) * 1000000000ull + ((q % f) * 1000000000ull) / f;
}

static inline int bench_cmp_u64(const void* a, const void* b) {
    const u64 x = *(const u64*)a;
    const u64 y = *(const u64*)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* Keeps an accumulator in a benchmark from being optimized away. */
static inline void bench_sink(const void* p) {
    static volatile u8 g_sink;
    g_sink = *(const volatile u8*)p ^ g_sink;
}

static b32 g_bench_failed;

/* Every benchmark main returns bench_failed() so a printed FAIL is also a
   process failure, not just a line in the log. */
static inline int bench_failed(void) { return g_bench_failed ? 1 : 0; }

/* threshold_ns <= 0 means "for the record", always pass. */
static inline void bench_report(const char* name, BenchFn fn, void* arg, usize iters,
                                f64 threshold_ns) {
    enum { REPS = 7 };
    fn(arg, iters / 4 ? iters / 4 : 1); /* warmup */

    u64 samples[REPS];
    for (int r = 0; r < REPS; ++r) {
        const u64 t0 = bench_now_ns();
        fn(arg, iters);
        const u64 t1 = bench_now_ns();
        samples[r] = t1 > t0 ? (t1 - t0) : 1;
    }
    qsort(samples, REPS, sizeof samples[0], bench_cmp_u64);
    const f64 per_op = (f64)samples[REPS / 2] / (f64)iters;

    const char* verdict = "";
    if (threshold_ns > 0.0) {
        if (per_op <= threshold_ns) verdict = "pass";
        else if (per_op <= threshold_ns * 2.0) verdict = "close";
        else {
            verdict = "FAIL";
            g_bench_failed = 1;
        }
    }
    printf("%-28s %10.2f ns/op", name, per_op);
    if (threshold_ns > 0.0) printf("  (ref %.0f ns)  %s", threshold_ns, verdict);
    printf("\n");
    fflush(stdout);
}

#endif
