#ifndef JOBS_JOBS_INTERNAL_H
#define JOBS_JOBS_INTERNAL_H

#include "base/mem.h"
#include "jobs/deque.h"
#include "jobs/injector.h"
#include "jobs/jobs.h"
#include "platform/platform.h"

/* Pool internals shared by jobs.c, counter.c and parallel_for.c. Public users
   see jobs/jobs.h only; this header exists because the counter table, the
   worker loop and parallel_for all read the same structures, and the unity
   build makes that sharing free. */

typedef struct JobDep {
    JobFn fn;
    u32   size;
    u32   prio;
    u8    payload[JOBS_PAYLOAD_MAX];
} JobDep;

/* The handle lives in its slot (slot->handle) and points at the pool and
   index, so the slot can be found again without guessing a container offset.
   The generation sits next to the state it guards. */
typedef struct JobCounter {
    struct JobPool* pool;
    u32             index;
    u32             gen;
} JobCounter;

typedef struct JobCounterSlot {
    _Alignas(CACHE_LINE) u32 count; /* atomic: decrements remaining */
    u32 gen;      /* atomic: bumped on release, detects stale handles */
    u32 state;    /* atomic: 0 free, 1 claimed */
    u32 deps_len; /* atomic: continuations registered, published on each add */
    /* Set by the last decrementer after its continuations are queued. The
       waiter must see it in addition to count == 0: the decrement happens
       before the job finishes its bookkeeping, so count alone can hit zero
       while the counter is still in use. */
    u32 done; /* atomic */
    u32 pad;
    JobDep deps[JOBS_DEPS_MAX];
    JobCounter handle; /* last: keeps the atomics on the slot's first line */
} JobCounterSlot;

typedef struct JobPool {
    Jobs* owner;
    u32   kind;         /* 0 frame, 1 io */
    u32   worker_count; /* worker threads; the main thread is never one */
    u32   started;      /* workers whose context and thread exist (teardown bound) */

    /* One context, deque and thread per worker, allocated as flat arrays. The
       worker's identity is its ThreadCtx pointer inside ctxs: no table lookup,
       no global, and a context from another pool simply falls out of range. */
    ThreadCtx* ctxs;
    JobDeque*  deques;
    Job*       deque_bufs;
    Thread**   threads;
    u32        deque_cap;

    JobInjector   injectors[JOB_PRIO_COUNT];
    InjectorSlot* injector_bufs;
    u32           injector_cap;

    JobCounterSlot* counters;
    u32             counter_cap;
    u32             counters_live; /* atomic: number of claimed counters */
    u32             claim_hint;    /* atomic: hint, ownership is the slot CAS */

    Allocator alloc;

    /* Sleep/wake. `epoch` is bumped on every enqueue and every completion, so
       a worker that parks after the last signal is still released: the waiter
       loads the epoch before its final check, and platform_wait compares that
       value with the word. Spurious wakeups are part of the contract. */
    _Alignas(CACHE_LINE) u32 epoch;    /* atomic */
    _Alignas(CACHE_LINE) u32 sleepers; /* atomic: workers parked */
    _Alignas(CACHE_LINE) u32 pending;  /* atomic: jobs queued or running */
    u32 stop;                          /* atomic: set at shutdown */
    u32 spin_iters;
} JobPool;

struct Jobs {
    Allocator  alloc;
    JobsConfig cfg;
    JobPool    frame;
    JobPool    io;
    b32        has_io;
};

#define JOBS_NO_SLOT 0xFFFFFFFFu

/* The worker slot this context owns in this pool, or JOBS_NO_SLOT. Identity is
   the pointer, so a host context that merely borrows worker_id 0 (or any
   other) is never mistaken for a worker. */
static inline u32 jobs_pool_own_slot(const JobPool* pool, const ThreadCtx* ctx) {
    if (ctx == NULL || pool->ctxs == NULL || pool->worker_count == 0) return JOBS_NO_SLOT;
    const uintptr_t p = (uintptr_t)ctx;
    const uintptr_t first = (uintptr_t)pool->ctxs;
    const uintptr_t last = first + (uintptr_t)pool->worker_count * sizeof(ThreadCtx);
    if (p < first || p >= last) return JOBS_NO_SLOT;
    if ((p - first) % sizeof(ThreadCtx) != 0) return JOBS_NO_SLOT;
    return (u32)((p - first) / sizeof(ThreadCtx));
}

/* ---- pool (jobs.c) ---- */

/* Enqueues j: into the owner's deque when ctx owns one, the injector otherwise.
   Takes the job by value and accounts it in pending. False when the queue is
   full and nothing was queued; the caller then still owns the work. */
b32 jobs_pool_push(JobPool* pool, ThreadCtx* ctx, const Job* j);

/* Runs one available job on this thread (own deque, injector, steal); false
   when the pool had nothing right now. */
b32 jobs_pool_run_one(JobPool* pool, ThreadCtx* ctx);

/* Bumps the epoch and wakes parked workers. */
void jobs_pool_signal(JobPool* pool);

/* True when no job is queued or running in this pool. */
static inline b32 jobs_pool_idle(const JobPool* pool) {
    return __atomic_load_n(&pool->pending, __ATOMIC_ACQUIRE) == 0;
}

/* The counter table's entry points are declared in counter.h, which includes
   this header; keeping one declaration of each avoids drift. */

#endif
