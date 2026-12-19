#include "jobs/jobs_internal.h"

#include "base/assert.h"
#include "jobs/counter.h"
#include "jobs/job_debug.h"
#include "platform/platform.h"

/* The pool.

   Ownership: each worker owns one deque and pushes into it; every other
   submitter (the main thread, a job of another pool, an external thread) goes
   through the injector. A worker looks for work in this order — its own deque
   (LIFO, so the data it just touched stays hot), the high injector, the low
   injector, then a steal from a random sibling. LIFO on the owner path is also
   what keeps parallel_for's chunks near the worker that spawned them.

   Idle policy: spin on the queues for spin_iters, then park on the pool epoch.
   Every enqueue and every completion bumps the epoch, so a worker that parks
   after the last signal is still released — the waiter loads the epoch before
   its final check, so WaitOnAddress compares against a value a signal already
   changed. The timeout is a safety net; a missed wake costs latency, not
   correctness.

   `pending` counts queued plus running jobs. It is incremented before a job
   becomes visible and decremented after its function, its counter decrement
   and its continuations are done, so "pending == 0" is a real quiescence
   signal. */

enum { JOBS_PARK_TIMEOUT_MS = 20 };

/* ---- configuration ---- */

JobsConfig jobs_config_default(void) {
    const CpuInfo cpu = platform_cpu_info();
    JobsConfig c;
    /* Workers = physical cores - 1, the main thread helps. At least one, so a
       single-core box cannot wedge a pool whose only "other thread" is idle. */
    c.workers = cpu.physical > 1 ? cpu.physical - 1 : 1;
    if (c.workers > JOBS_MAX_WORKERS) c.workers = JOBS_MAX_WORKERS;
    /* One IO worker when a spare physical core exists; the pool is separate
       from frame work so a long IO job cannot starve the frame. */
    c.io_workers = cpu.physical > 2 ? 1 : 0;
    c.deque_cap = 256;
    c.injector_cap = 1024;
    c.max_counters = 256;
    c.spin_iters = 200;
    c.scratch_reserve = 4 * 1024 * 1024;
    c.frame_reserve = 4 * 1024 * 1024;
    return c;
}

/* ---- signals ---- */

void jobs_pool_signal(JobPool* pool) {
    /* Release: a worker released by this bump also sees the job write that
       preceded it (its wait returns, then it loads the queue). */
    __atomic_fetch_add(&pool->epoch, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&pool->sleepers, __ATOMIC_RELAXED) != 0) {
        platform_wake(&pool->epoch);
    }
}

/* ---- job execution ---- */

static void jobs_exec(JobPool* pool, ThreadCtx* ctx, Job* j) {
    job_debug_enter(ctx);
    if (j->fn != NULL) j->fn(ctx, j->size != 0 ? j->payload : NULL);
    job_debug_leave(ctx);

    if (j->counter != NULL) {
        if (jobs_counter_dec_gen(j->counter, j->gen)) jobs_counter_queue_deps(j->counter, ctx);
    }

    /* Acq_rel: pairs with the acquire in jobs_pool_idle, so a waiter that sees
       zero also sees every write the job made. */
    __atomic_fetch_sub(&pool->pending, 1, __ATOMIC_ACQ_REL);
    jobs_pool_signal(pool);
}

/* ---- enqueue ---- */

b32 jobs_pool_push(JobPool* pool, ThreadCtx* ctx, const Job* j) {
    ASSERT(j->prio < JOB_PRIO_COUNT);
    ASSERT(j->size <= JOBS_PAYLOAD_MAX);

    /* Count the job BEFORE it becomes visible. The other order is a lost update:
       a worker can pop and decrement the job between the push and the
       increment, and the decrement then wraps pending to UINT32_MAX, so the
       pool never reads idle again. Over-counting for an instant is harmless:
       a waiter that sees pending > 0 with an empty queue simply spins once
       more (jobs_wait_idle's loop and jobs_wait's poll both re-check). */
    __atomic_fetch_add(&pool->pending, 1, __ATOMIC_RELAXED);

    const u32 own = jobs_pool_own_slot(pool, ctx);
    b32 queued;
    if (own != JOBS_NO_SLOT && job_deque_push(&pool->deques[own], j)) {
        queued = 1;
    } else {
        /* Full deque, or no deque of our own: the injector is the shared path
           and the only one external threads have. */
        queued = job_injector_push(&pool->injectors[j->prio], j);
    }
    if (!queued) {
        __atomic_fetch_sub(&pool->pending, 1, __ATOMIC_RELAXED);
        return 0;
    }

    jobs_pool_signal(pool);
    return 1;
}

/* ---- work selection ---- */

static b32 job_pool_has_queued(const JobPool* pool) {
    for (u32 i = 0; i < pool->worker_count; ++i) {
        if (job_deque_len(&pool->deques[i]) != 0) return 1;
    }
    for (u32 p = 0; p < JOB_PRIO_COUNT; ++p) {
        if (job_injector_len(&pool->injectors[p]) != 0) return 1;
    }
    return 0;
}

/* xorshift victim selection: cheap, no shared state, and different seeds give
   different walk orders. */
static u32 job_pool_next_random(u32* state, u32 bound) {
    u32 x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x % bound;
}

b32 jobs_pool_run_one(JobPool* pool, ThreadCtx* ctx) {
    Job j;

    const u32 own = jobs_pool_own_slot(pool, ctx);
    if (own != JOBS_NO_SLOT && job_deque_pop(&pool->deques[own], &j)) {
        jobs_exec(pool, ctx, &j);
        return 1;
    }

    for (u32 p = 0; p < JOB_PRIO_COUNT; ++p) {
        if (job_injector_pop(&pool->injectors[p], &j)) {
            jobs_exec(pool, ctx, &j);
            return 1;
        }
    }

    if (pool->worker_count > 1) {
        /* One pass over the siblings starting at a random offset, so a busy
           neighbour is skipped and one empty deque does not end the search. */
        u32 rng = (ctx != NULL ? ctx->worker_id : 0u) * 2654435761u + 1u;
        const u32 start = job_pool_next_random(&rng, pool->worker_count);
        for (u32 n = 0; n < pool->worker_count; ++n) {
            const u32 victim = (start + n) % pool->worker_count;
            if (victim == own) continue;
            if (job_deque_steal(&pool->deques[victim], &j)) {
                jobs_exec(pool, ctx, &j);
                return 1;
            }
        }
    }
    return 0;
}

/* ---- idle ---- */

static void job_worker_idle(JobPool* pool) {
    for (u32 i = 0; i < pool->spin_iters; ++i) {
        if (__atomic_load_n(&pool->stop, __ATOMIC_RELAXED) || job_pool_has_queued(pool)) return;
        cpu_pause();
    }

    /* Load the epoch before the final check: a signal that lands between the
       check and the wait changes the word WaitOnAddress compares, so the wait
       returns immediately instead of sleeping through the work. */
    const u32 epoch = __atomic_load_n(&pool->epoch, __ATOMIC_RELAXED);
    if (__atomic_load_n(&pool->stop, __ATOMIC_RELAXED) || job_pool_has_queued(pool)) return;

    __atomic_fetch_add(&pool->sleepers, 1, __ATOMIC_RELAXED);
    platform_wait(&pool->epoch, epoch, JOBS_PARK_TIMEOUT_MS);
    __atomic_fetch_sub(&pool->sleepers, 1, __ATOMIC_RELAXED);
}

static void job_worker_main(void* arg) {
    JobPool* pool = (JobPool*)arg;
    ThreadCtx* ctx = platform_thread_ctx();
    ASSERT(ctx != NULL);
    while (!__atomic_load_n(&pool->stop, __ATOMIC_ACQUIRE)) {
        if (jobs_pool_run_one(pool, ctx)) continue;
        job_worker_idle(pool);
    }
}

/* ---- setup and teardown ---- */

/* Allocates one pool's arrays. The caller has already validated the config.
   On failure the pool is left half-built and job_pool_destroy frees what exists. */
static b32 job_pool_create(Jobs* js, JobPool* pool, u32 kind, u32 worker_count) {
    pool->owner = js;
    pool->kind = kind;
    pool->worker_count = worker_count;
    pool->alloc = js->alloc;
    pool->deque_cap = js->cfg.deque_cap;
    pool->injector_cap = js->cfg.injector_cap;
    pool->spin_iters = js->cfg.spin_iters;

    for (u32 p = 0; p < JOB_PRIO_COUNT; ++p) {
        InjectorSlot* slots =
            (InjectorSlot*)mem_alloc(&pool->alloc, (usize)pool->injector_cap * sizeof(*slots),
                                     CACHE_LINE);
        if (slots == NULL) return 0;
        job_injector_init(&pool->injectors[p], slots, pool->injector_cap);
    }
    jobs_counter_table_init(pool, &pool->alloc, js->cfg.max_counters);
    if (pool->counters == NULL) return 0;

    if (worker_count == 0) return 1;
    pool->ctxs =
        (ThreadCtx*)mem_alloc(&pool->alloc, (usize)worker_count * sizeof(ThreadCtx), CACHE_LINE);
    pool->deques =
        (JobDeque*)mem_alloc(&pool->alloc, (usize)worker_count * sizeof(JobDeque), CACHE_LINE);
    pool->deque_bufs =
        (Job*)mem_alloc(&pool->alloc, (usize)worker_count * (usize)pool->deque_cap * sizeof(Job),
                        CACHE_LINE);
    pool->threads =
        (Thread**)mem_alloc(&pool->alloc, (usize)worker_count * sizeof(Thread*), CACHE_LINE);
    if (pool->ctxs == NULL || pool->deques == NULL || pool->deque_bufs == NULL ||
        pool->threads == NULL) {
        return 0;
    }
    mem_zero(pool->threads, (usize)worker_count * sizeof(Thread*));
    for (u32 i = 0; i < worker_count; ++i) {
        job_deque_init(&pool->deques[i], pool->deque_bufs + (usize)i * pool->deque_cap,
                       pool->deque_cap);
    }
    return 1;
}

/* Starts the worker threads. Their ThreadCtx lives in pool->ctxs and dies with
   the pool, so a worker never has to allocate one itself. */
static b32 job_pool_start(JobPool* pool) {
    for (u32 i = 0; i < pool->worker_count; ++i) {
        ThreadCtx* ctx = &pool->ctxs[i];
        if (!thread_ctx_init(ctx, i, pool->owner->cfg.scratch_reserve,
                             pool->owner->cfg.frame_reserve)) {
            return 0;
        }
        /* teardown must not destroy a context that was never initialized, and
           a failed start is exactly when that would happen. */
        pool->started = i + 1;
        Thread* t = platform_thread_create(job_worker_main, pool, "job-worker", ctx);
        if (t == NULL) return 0;
        pool->threads[i] = t;
    }
    return 1;
}

static void job_pool_destroy(JobPool* pool) {
    if (pool->threads != NULL) {
        /* Stop flag before the signal: a worker that is spinning sees it on
           its next check, a parked one is woken by the epoch bump. */
        __atomic_store_n(&pool->stop, 1, __ATOMIC_RELEASE);
        jobs_pool_signal(pool);
        for (u32 i = 0; i < pool->started; ++i) {
            platform_thread_join(pool->threads[i]);
            pool->threads[i] = NULL;
        }
        mem_free(&pool->alloc, pool->threads, (usize)pool->worker_count * sizeof(Thread*),
                 CACHE_LINE);
        pool->threads = NULL;
    }
    if (pool->ctxs != NULL) {
        for (u32 i = 0; i < pool->started; ++i) thread_ctx_destroy(&pool->ctxs[i]);
        mem_free(&pool->alloc, pool->ctxs, (usize)pool->worker_count * sizeof(ThreadCtx),
                 CACHE_LINE);
        pool->ctxs = NULL;
    }
    if (pool->deque_bufs != NULL) {
        mem_free(&pool->alloc, pool->deque_bufs,
                 (usize)pool->worker_count * (usize)pool->deque_cap * sizeof(Job), CACHE_LINE);
        pool->deque_bufs = NULL;
    }
    if (pool->deques != NULL) {
        mem_free(&pool->alloc, pool->deques, (usize)pool->worker_count * sizeof(JobDeque),
                 CACHE_LINE);
        pool->deques = NULL;
    }
    for (u32 p = 0; p < JOB_PRIO_COUNT; ++p) {
        if (pool->injectors[p].slots != NULL) {
            mem_free(&pool->alloc, pool->injectors[p].slots,
                     (usize)pool->injector_cap * sizeof(InjectorSlot), CACHE_LINE);
            pool->injectors[p].slots = NULL;
        }
    }
    if (pool->counters != NULL) jobs_counter_table_destroy(pool);
}

/* ---- public API ---- */

Jobs* jobs_init(Allocator* a, const JobsConfig* cfg) {
    ASSERT(a != NULL);
    ASSERT(cfg != NULL);
    JobsConfig eff = *cfg;
    if (eff.workers == 0) {
        const CpuInfo cpu = platform_cpu_info();
        eff.workers = cpu.physical > 1 ? cpu.physical - 1 : 1;
        if (eff.workers > JOBS_MAX_WORKERS) eff.workers = JOBS_MAX_WORKERS;
    }
    if (eff.workers > JOBS_MAX_WORKERS || eff.io_workers > JOBS_MAX_WORKERS) return NULL;
    if ((u64)eff.workers + (u64)eff.io_workers > JOBS_MAX_TOTAL_WORKERS) return NULL;
    if (!mem_is_pow2(eff.deque_cap) || eff.deque_cap < JOB_DEQUE_MIN_CAP) return NULL;
    if (!mem_is_pow2(eff.injector_cap) || eff.injector_cap < 2) return NULL;
    if (eff.max_counters < 1 || eff.max_counters > JOBS_MAX_COUNTERS) return NULL;

    Jobs* js = (Jobs*)mem_alloc(a, sizeof(Jobs), CACHE_LINE);
    if (js == NULL) return NULL;
    mem_zero(js, sizeof *js);
    js->alloc = *a;
    js->cfg = eff;
    js->has_io = eff.io_workers != 0;

    if (!job_pool_create(js, &js->frame, 0, eff.workers)) goto fail;
    if (js->has_io && !job_pool_create(js, &js->io, 1, eff.io_workers)) goto fail;
    /* Threads start last: job_worker_main requires every array to be in place. */
    if (!job_pool_start(&js->frame)) goto fail;
    if (js->has_io && !job_pool_start(&js->io)) goto fail;
    return js;

fail:
    job_pool_destroy(&js->io);
    job_pool_destroy(&js->frame);
    mem_free(a, js, sizeof *js, CACHE_LINE);
    return NULL;
}

void jobs_shutdown(Jobs* js) {
    if (js == NULL) return;
    /* The caller is an external thread and helps with everything still queued
       before the workers stop. A job that never completes hangs here, which is
       the failure it would cause anyway. */
    ThreadCtx* ctx = platform_thread_ctx();
    for (;;) {
        if (jobs_pool_idle(&js->frame) && (!js->has_io || jobs_pool_idle(&js->io))) break;
        if (ctx != NULL) {
            if (!jobs_pool_idle(&js->frame) && jobs_pool_run_one(&js->frame, ctx)) continue;
            if (js->has_io && !jobs_pool_idle(&js->io) &&
                jobs_pool_run_one(&js->io, ctx)) continue;
        }
        platform_yield();
    }
    job_pool_destroy(&js->io);
    job_pool_destroy(&js->frame);
    mem_free(&js->alloc, js, sizeof *js, CACHE_LINE);
}

/* One enqueue path for every submit variant: they differ only in the pool, the
   priority, and whether a counter rides along (a counted job's own decrement is
   what queues the continuations, so there is no separate completion path). */
static b32 job_push(JobPool* pool, JobFn fn, const void* payload, usize size, u32 prio,
                    JobCounter* c) {
    ASSERT(prio < JOB_PRIO_COUNT);
    ASSERT(c == NULL || c->gen != 0);
    if (size > JOBS_PAYLOAD_MAX) return 0;

    Job j;
    mem_zero(&j, sizeof j);
    j.fn = fn;
    j.prio = prio;
    j.size = (u32)size;
    if (c != NULL) {
        j.counter = c;
        j.gen = c->gen;
    }
    if (size != 0 && payload != NULL) mem_copy(j.payload, payload, size);
    return jobs_pool_push(pool, platform_thread_ctx(), &j);
}

/* Runs the body on this thread, with the nesting depth the debug rules read. */
static void job_run_now(ThreadCtx* ctx, JobFn fn, void* payload) {
    job_debug_enter(ctx);
    fn(ctx, payload);
    job_debug_leave(ctx);
}

b32 job_submit(Jobs* js, JobFn fn, const void* payload, usize size, u32 prio) {
    ASSERT(js != NULL);
    return job_push(&js->frame, fn, payload, size, prio, NULL);
}

b32 job_submit_counted(Jobs* js, JobCounter* c, JobFn fn, const void* payload, usize size,
                       u32 prio) {
    ASSERT(js != NULL);
    ASSERT(c != NULL);
    return job_push(&js->frame, fn, payload, size, prio, c);
}

b32 job_submit_io(Jobs* js, JobFn fn, const void* payload, usize size) {
    ASSERT(js != NULL);
    if (!js->has_io) return 0;
    return job_push(&js->io, fn, payload, size, JOB_PRIO_LOW, NULL);
}

b32 job_submit_io_counted(Jobs* js, JobCounter* c, JobFn fn, const void* payload, usize size) {
    ASSERT(js != NULL);
    ASSERT(c != NULL);
    if (!js->has_io) return 0;
    return job_push(&js->io, fn, payload, size, JOB_PRIO_LOW, c);
}

void job_fallback_counted(ThreadCtx* ctx, JobCounter* c, JobFn fn, const void* payload,
                          usize size) {
    ASSERT(fn != NULL);
    ASSERT(c != NULL);
    ASSERT(size <= JOBS_PAYLOAD_MAX);
    if (size > JOBS_PAYLOAD_MAX) size = JOBS_PAYLOAD_MAX;
    /* Match the queued path: the callback receives a mutable inline copy. */
    u8 copy[JOBS_PAYLOAD_MAX];
    if (size != 0) {
        if (payload != NULL) mem_copy(copy, payload, size);
        else mem_zero(copy, size);
    }
    job_run_now(ctx, fn, size != 0 ? copy : NULL);
    if (jobs_counter_dec_gen(c, c->gen)) jobs_counter_queue_deps(c, ctx);
}

void job_run_inline(ThreadCtx* ctx, JobFn fn, void* payload) {
    ASSERT(fn != NULL);
    job_run_now(ctx, fn, payload);
}
