#ifndef JOBS_JOB_DEBUG_H
#define JOBS_JOB_DEBUG_H

#include "base/assert.h"
#include "base/types.h"
#include "platform/thread.h"

/* The M5 invariants that only debug builds can afford to check (CLAUDE.md
   section 5, ROADMAP M5 step 7):

   - a job never waits inside itself; waiting is for external threads only;
   - a job runs with the ThreadCtx of the thread that took it, so nesting is
     visible in ctx->job_depth and nothing else has to be trusted.

   job_depth is per ThreadCtx, not per pool: the same worker can take jobs from
   the frame and the IO pool, and a job from one must not hide a wait in the
   other. In release the counter is still maintained (it is two increments on
   the job path, well under the benchmark noise) because the assertions are
   what is expensive, not the bookkeeping. */

static inline void job_debug_enter(ThreadCtx* ctx) {
    /* NULL is a thread that never installed a context (a bare test, platform
       code). It cannot allocate from scratch arenas, so a job that needs them
       must be given a real context by its caller; the nesting depth simply has
       nowhere to live here. */
    if (ctx != NULL) ++ctx->job_depth;
}

static inline void job_debug_leave(ThreadCtx* ctx) {
    if (ctx == NULL) return;
    ASSERT(ctx->job_depth > 0);
    --ctx->job_depth;
}

/* Called by every function that waits. NULL is allowed: a caller without a
   context (a bare test, platform code) cannot be inside a job. */
static inline void job_debug_assert_external(const ThreadCtx* ctx) {
    UNUSED(ctx); /* ASSERT compiles to nothing in release */
    ASSERT(ctx == NULL || ctx->job_depth == 0);
}

#endif
