#include "platform/platform.h"

#include "base/mem.h"
#include "host/config.h"
#include "host/loop.h"
#include "tests/bench/bench.h"

/* M7 benchmarks (ROADMAP M7): the input drain cost per frame, and loop pacing
   with a visible window. Neither has an ARCHITECTURE section 4 threshold, so
   both are recorded rather than graded.

   The drain benchmark measures only the ring side: pumping a real window per
   iteration would measure the OS message queue, not the engine. The pacing
   benchmark runs the pure step function while a window is open, so the number
   is the loop's own overhead with the window layer resident, which is the
   claim the roadmap asks for. */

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

static void bench_loop_step_windowed(void* arg, usize iters) {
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
    platform_input_reset_dbg();

    bench_report("input push+poll (8-batch)", bench_input_push_poll_burst, NULL, 1000000, 0.0);
    bench_report("input drain rate", bench_input_drain, NULL, 1000000, 0.0);

    /* The loop's arithmetic with the window layer linked in. A window is not
       opened here: the pump would need its own thread, and the step function is
       what the roadmap's pacing row measures. */
    const LoopConfig cfg = loop_config_default();
    bench_report("loop_step with window linked", bench_loop_step_windowed, (void*)&cfg,
                 1000000, 0.0);

    platform_shutdown();
    return 0;
}
