#include "platform/platform.h"

#include "base/mem.h"
#include "host/config.h"
#include "host/loop.h"
#include "tests/bench/bench.h"

/* Benchmarks: the input ring drain cost. There is no reference threshold for
   input, so the numbers are recorded rather than graded. The benchmark
   measures only the ring side; pumping a real window per iteration would
   measure the OS message queue, not the engine. */

static void bench_input_drain(void* arg, usize iters) {
    (void)arg;
    u32 drained = 0;
    for (usize i = 0; i < iters; ++i) {
        InputEvent e;
        e.kind = INPUT_MOUSE_MOVE;
        e.device = 0;
        e.code = 0;
        e.a = 1;
        e.b = 1;
        (void)platform_input_push(&e);
        if (platform_input_poll(&e)) ++drained;
    }
    bench_sink(&drained);
}

/* Drain the ring so the next iteration starts empty; a full ring would refuse
   pushes and skew the timing. */
static void bench_input_push_poll_burst(void* arg, usize iters) {
    (void)arg;
    InputEvent e;
    e.kind = INPUT_KEY_DOWN;
    e.device = 0;
    e.code = 'W';
    e.a = 1;
    e.b = 0;
    /* Batches of 8: push 8, poll 8. A single push/poll pair measures the
       branch, not the ring. */
    for (usize i = 0; i < iters; i += 8) {
        for (u32 k = 0; k < 8; ++k) (void)platform_input_push(&e);
        for (u32 k = 0; k < 8; ++k) (void)platform_input_poll(&e);
    }
}

int main(void) {
    platform_init();
    platform_input_reset_dbg();

    bench_report("input push+poll (8-batch)", bench_input_push_poll_burst, NULL, 1000000, 0.0);
    bench_report("input drain rate", bench_input_drain, NULL, 1000000, 0.0);

    platform_shutdown();
    return bench_failed();
}
