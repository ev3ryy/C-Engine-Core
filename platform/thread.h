#ifndef PLATFORM_THREAD_H
#define PLATFORM_THREAD_H

#include "alloc/alloc.h"
#include "base/compiler.h"
#include "base/types.h"

/* The explicit per-thread context (CLAUDE.md section 5 "TLS and ThreadCtx"):
   scratch arenas, frame arena, profiler ring and worker id, passed to every
   callback and job. TLS is only used inside platform/ to find it on threads
   the engine did not create.

   Declared at the platform boundary (ROADMAP 1.6, confirmed before M2): alloc
   sits below platform and supplies the arenas, so platform may include alloc;
   the profiler ring stays opaque until M3 fills it in. */

typedef struct ProfRing ProfRing; /* opaque; core/profiler fills it at M3 */
typedef struct EvRing   EvRing;   /* opaque; core/events fills it at M6 */

typedef struct ThreadCtx {
    /* Cache-line aligned so two contexts never share a line (CLAUDE.md section
       5, false sharing); sizeof is therefore a multiple of CACHE_LINE. */
    _Alignas(CACHE_LINE) Scratch scratch;
    Frame     frame;
    ProfRing* prof;
    /* The event bus ring this context posts through (M6); NULL until the bus
       attaches it, and event_post asserts on a NULL rather than dropping. */
    EvRing*   ev;
    u32       worker_id;
    /* Jobs running on this thread right now (M5): the debug assertion that a
       job never waits inside itself reads it, and it is per thread because a
       worker takes jobs from both pools. */
    u32       job_depth;
} ThreadCtx;

STATIC_ASSERT(sizeof(ThreadCtx) % CACHE_LINE == 0, "ThreadCtx is cache-line sized");

/* Creates both scratch arenas and the frame arena. The reserves are address
   space only; pages commit as the arenas are used. */
b32  thread_ctx_init(ThreadCtx* ctx, u32 worker_id, usize scratch_reserve, usize frame_reserve);
void thread_ctx_destroy(ThreadCtx* ctx);

#endif
