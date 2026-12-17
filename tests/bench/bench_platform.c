#include "platform/platform.h"

#include "host/config.h"
#include "host/loop.h"
#include "tests/bench/bench.h"

/* M2 benchmarks (ROADMAP M2): TSC-vs-QPC read cost, and the loop's per-
   iteration overhead. The loop benchmark runs the pure step function, not the
   paced loop, so it measures the arithmetic the loop adds per frame. */

static void bench_time_read(void* arg, usize iters) {
    (void)arg;
    u64 acc = 0;
    for (usize i = 0; i < iters; ++i) acc += platform_time_ns();
    bench_sink(&acc);
}

static void bench_ticks_read(void* arg, usize iters) {
    (void)arg;
    u64 acc = 0;
    for (usize i = 0; i < iters; ++i) acc += platform_ticks();
    bench_sink(&acc);
}

static void bench_loop_step(void* arg, usize iters) {
    const LoopConfig* cfg = (const LoopConfig*)arg;
    u64 acc = 0;
    u32 total = 0;
    for (usize i = 0; i < iters; ++i) {
        const LoopStepState s = host_loop_step(acc, 997000, cfg);
        acc = s.acc_ns;
        total += s.steps;
    }
    bench_sink(&total);
}

int main(void) {
    platform_init();

    const LoopConfig cfg = loop_config_default();
    bench_report("time_ns read", bench_time_read, NULL, 2000000, 0.0);
    bench_report("ticks read", bench_ticks_read, NULL, 2000000, 0.0);
    bench_report("loop_step per frame", bench_loop_step, (void*)&cfg, 1000000, 0.0);

    platform_shutdown();
    return 0;
}
