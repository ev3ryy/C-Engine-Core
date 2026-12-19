#ifndef HOST_LOOP_H
#define HOST_LOOP_H

#include "base/types.h"
#include "host/config.h"
#include "platform/platform.h"

/* The main loop: integer-nanosecond time, fixed step with an accumulator, a
   per-frame step limit, a dt clamp after a pause, and `alpha` for
   interpolation. Frame phases:
     input -> events flush -> frame (fixed steps + render) -> plugin update ->
     reload barrier -> optional barrier callback -> pacing
   The input phase drains the input ring into LoopCallbacks.input; the events
   flush runs the bus the callback installed. */

typedef struct Engine Engine; /* host-owned singleton (host/engine.h) */
typedef struct Events Events;
typedef struct PluginRegistry PluginRegistry;

typedef struct LoopFrameInfo {
    u64 frame_index;
    u64 dt_var_ns; /* measured frame time, clamped to max_dt_ns */
    u32 steps;     /* fixed steps run this frame */
    f32 alpha;     /* interpolation factor in [0, 1) */
    b32 quit;
} LoopFrameInfo;

typedef struct LoopCallbacks {
    /* Called once per frame after the fixed steps. Runs the caller's fixed
       steps and render; sets info->quit to stop. */
    void (*frame)(Engine* e, LoopFrameInfo* info, void* user);
    void* user;
    /* The event bus to flush at the events-flush phase, before this frame's
       fixed steps: work posted during the last frame is visible before any
       step runs. event_flush asserts it is called on the thread the bus
       attached as main, so a loop on another thread must pass NULL (or the
       bus must have attached that thread). NULL skips the phase. */
    Events* events;
    /* Called once per drained input event at the input phase, before the events
       flush. NULL skips delivery; the ring is still drained, because a ring
       nobody empties fills and starts dropping. */
    void (*input)(Engine* e, const InputEvent* ev, void* user);
    /* Polled once per frame before the input phase; nonzero ends the loop. The
       engine thread uses it to notice a window that the pump thread saw close,
       which is a fact no callback argument carries. NULL never quits. */
    b32 (*should_quit)(void* user);
    /* The plugin registry to update and to check for reloads. Update runs after
       the frame callback; the reload check runs at the frame barrier, which is
       the only place a reload may happen. NULL skips both. */
    PluginRegistry* plugins;
    ThreadCtx*      plugins_ctx; /* the context plugins update with; NULL uses none */
    /* Optional frame-barrier hook run after plugin update and reload (where
       profiler collection or host bookkeeping belongs). NULL skips it. */
    void (*barrier)(Engine* e, const LoopFrameInfo* info, void* user);
} LoopCallbacks;

void host_loop_run(Engine* e, const LoopConfig* cfg, const LoopCallbacks* cb);

/* The pure part of the loop, public so its test can drive it with a fake
   clock: feeds dt_ns into the previous accumulator and reports how many fixed
   steps to run and the leftover accumulator (< fixed_step_ns). dt_ns is
   clamped to max_dt_ns first, and a backlog past max_steps is discarded so the
   loop cannot spiral. */
typedef struct LoopStepState {
    u64 acc_ns;  /* < fixed_step_ns after the call */
    u32 steps;   /* steps the caller must run */
    u32 clamped; /* 1 when dt_ns exceeded max_dt_ns */
    u32 dropped; /* 1 when the step limit discarded a backlog */
} LoopStepState;

LoopStepState host_loop_step(u64 prev_acc_ns, u64 dt_ns, const LoopConfig* cfg);

/* acc_ns / step_ns as a float in [0, 1); zero step means no fraction. */
f32 host_loop_alpha(u64 acc_ns, u64 step_ns);

#endif
