#include "host/loop.h"

#include "base/assert.h"
#include "core/events.h"
#include "plugin/plugin.h"

/* Integer nanoseconds, accumulator, step limit, dt clamp, alpha, and pacing
   that sleeps and then spins the last stretch so a 1 ms fixed step holds on an
   idle machine.

   Every decision here is integer: a floating accumulator drifts and cannot be
   reproduced in a test. */

#define PACING_SPIN_NS 200000ull /* the tail the loop busy-waits */

f32 host_loop_alpha(u64 acc_ns, u64 step_ns) {
    if (step_ns == 0) return 0.0f;
    return (f32)((f64)acc_ns / (f64)step_ns);
}

LoopStepState host_loop_step(u64 prev_acc_ns, u64 dt_ns, const LoopConfig* cfg) {
    ASSERT(cfg != NULL);
    ASSERT(cfg->fixed_step_ns != 0);
    LoopStepState s;
    s.acc_ns = 0;
    s.steps = 0;
    s.clamped = 0;
    s.dropped = 0;

    /* A debugger pause must not be simulated: clamp before accumulating, or
       the engine replays minutes of game time in one frame. */
    if (dt_ns > cfg->max_dt_ns) {
        dt_ns = cfg->max_dt_ns;
        s.clamped = 1;
    }

    u64 acc = prev_acc_ns > (u64)-1 - dt_ns ? (u64)-1 : prev_acc_ns + dt_ns;
    while (acc >= cfg->fixed_step_ns && s.steps < cfg->max_steps) {
        acc -= cfg->fixed_step_ns;
        ++s.steps;
    }
    if (acc >= cfg->fixed_step_ns) {
        /* Past the limit: keep the sub-step phase, drop the integer backlog.
           Running the backlog would make the next frame slower and the one
           after that slower still. */
        acc %= cfg->fixed_step_ns;
        s.dropped = 1;
    }
    s.acc_ns = acc;
    return s;
}

static void pacing_wait(u64 deadline_ns) {
    const u64 now = platform_time_ns();
    if (now >= deadline_ns) return;
    const u64 left = deadline_ns - now;
    if (left > PACING_SPIN_NS) {
        /* Timer resolution is ~0.5-1 ms; sleep all but the spin tail. */
        platform_sleep_ns(left - PACING_SPIN_NS);
    }
    while (platform_time_ns() < deadline_ns) {
        /* Short spin: yields between checks so a busy core does not starve the
           memory bus a pacing thread shares with workers. */
        platform_yield();
    }
}

void host_loop_run(Engine* e, const LoopConfig* cfg, const LoopCallbacks* cb) {
    ASSERT(cfg != NULL && cfg->fixed_step_ns != 0);
    ASSERT(cb != NULL && cb->frame != NULL); /* render/barrier is not optional */

    u64 acc_ns = 0;
    u64 frame_index = 0;
    u64 last_ns = platform_time_ns();
    u64 deadline_ns = last_ns + cfg->fixed_step_ns;

    for (;;) {
        const u64 now_ns = platform_time_ns();
        const u64 dt_ns = now_ns > last_ns ? now_ns - last_ns : 0;
        last_ns = now_ns;

        const LoopStepState st = host_loop_step(acc_ns, dt_ns, cfg);
        acc_ns = st.acc_ns;

        if (cb->should_quit != NULL && cb->should_quit(cb->user)) return;

        /* Input first, so a fixed step sees this frame's keys and the events
           posted about them. The ring is drained even when the callback is
           NULL, or it fills and starts dropping. */
        InputEvent iev;
        while (platform_input_poll(&iev)) {
            if (cb->input != NULL) cb->input(e, &iev, cb->user);
        }

        /* Events are delivered before the fixed steps, so a step sees this
           frame's work. */
        if (cb->events != NULL) event_flush(cb->events);

        LoopFrameInfo info;
        info.frame_index = frame_index++;
        info.dt_var_ns = dt_ns > cfg->max_dt_ns ? cfg->max_dt_ns : dt_ns;
        info.steps = st.steps;
        info.alpha = host_loop_alpha(acc_ns, cfg->fixed_step_ns);
        info.quit = 0;

        /* The fixed steps are the update phase; the callback is render plus
           the frame barrier. */
        cb->frame(e, &info, cb->user);
        if (info.quit) return;

        /* Plugins update after the frame callback (fixed steps + render), so
           they see this frame's simulation. The reload check is the frame
           barrier: the only point where no plugin code is on the stack. */
        if (cb->plugins != NULL) {
            plugin_update_all(cb->plugins, cb->plugins_ctx, (f32)info.dt_var_ns / 1e9f);
#if PLUGIN_HOT_RELOAD
            plugin_reload_check(cb->plugins, cb->plugins_ctx);
#endif
        }
        if (cb->barrier != NULL) cb->barrier(e, &info, cb->user);

        /* One frame per fixed step: the loop's cadence is the simulation's.
           Falling behind rebases the deadline instead of bursting to catch up
           (the same spiral the step limit prevents). */
        deadline_ns += cfg->fixed_step_ns;
        const u64 after_ns = platform_time_ns();
        if (after_ns > deadline_ns + cfg->fixed_step_ns) {
            deadline_ns = after_ns + cfg->fixed_step_ns;
        }
        pacing_wait(deadline_ns);
    }
}
