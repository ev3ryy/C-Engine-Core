#include "jobs/counter.h"

#include "jobs/job_debug.h"
#include "jobs/jobs.h"

/* The counter table, public counter API, waiting and continuations — no worker
   loop here.

   Claim and release are lock-free: a CAS on each slot's state, searched from a
   per-pool hint, so jobs on several threads can create counters at once.
   Generation is bumped on claim and never becomes zero: a decrement that
   arrives after the counter was freed and recycled is detectable — debug
   asserts, release refuses to touch a slot it no longer owns, and the contract
   (jobs_wait before job_counter_free) keeps that from happening at all.

   Ordering on the count: acq_rel on every decrement. The release publishes the
   finishing job's writes to the thread that sees zero; the acquire gives that
   thread every earlier job's writes before it queues the continuations. */

/* ---- table ---- */

void jobs_counter_table_init(JobPool* pool, Allocator* a, u32 max) {
    pool->counters = (JobCounterSlot*)mem_alloc(a, (usize)max * sizeof(JobCounterSlot),
                                                CACHE_LINE);
    if (pool->counters == NULL) return;
    mem_zero(pool->counters, (usize)max * sizeof(JobCounterSlot));
    pool->counter_cap = max;
    pool->counters_live = 0;
    pool->claim_hint = 0;
}

void jobs_counter_table_destroy(JobPool* pool) {
    if (pool->counters == NULL) return;
    /* A live counter at shutdown is a caller bug: name it here rather than as
       a use-after-free later. */
    ASSERT(__atomic_load_n(&pool->counters_live, __ATOMIC_RELAXED) == 0);
    mem_free(&pool->alloc, pool->counters,
             (usize)pool->counter_cap * sizeof(JobCounterSlot), CACHE_LINE);
    pool->counters = NULL;
    pool->counter_cap = 0;
}

JobCounter* jobs_counter_claim(JobPool* pool, u32 expected) {
    ASSERT(expected > 0);
    const u32 hint = __atomic_load_n(&pool->claim_hint, __ATOMIC_RELAXED);
    for (u32 n = 0; n < pool->counter_cap; ++n) {
        const u32 i = (hint + n) % pool->counter_cap;
        JobCounterSlot* s = &pool->counters[i];
        u32 expected_state = 0;
        /* Acq_rel: the acquire sees the releasing owner's last writes, and the
           release hands the slot to whoever observes state == 0 next. */
        if (!__atomic_compare_exchange_n(&s->state, &expected_state, 1, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_RELAXED)) {
            continue;
        }
        __atomic_store_n(&pool->claim_hint, (i + 1) % pool->counter_cap, __ATOMIC_RELAXED);
        u32 gen = __atomic_load_n(&s->gen, __ATOMIC_RELAXED) + 1;
        if (gen == 0) gen = 1; /* zero is the invalid generation */
        __atomic_store_n(&s->gen, gen, __ATOMIC_RELAXED);
        s->deps_len = 0;
        __atomic_store_n(&s->done, 0, __ATOMIC_RELAXED);
        s->handle.pool = pool;
        s->handle.index = i;
        s->handle.gen = gen;
        /* Release: publishes gen, deps and the handle to the first job that
           reads them; its acquire is the first decrement. */
        __atomic_store_n(&s->count, expected, __ATOMIC_RELEASE);
        __atomic_fetch_add(&pool->counters_live, 1, __ATOMIC_RELAXED);
        return &s->handle;
    }
    return NULL; /* table full */
}

void jobs_counter_release(JobCounter* c) {
    ASSERT(c != NULL);
    JobPool* pool = c->pool;
    JobCounterSlot* s = &pool->counters[c->index];
    ASSERT(__atomic_load_n(&s->state, __ATOMIC_RELAXED) == 1);
    ASSERT(__atomic_load_n(&s->count, __ATOMIC_RELAXED) == 0);
    /* done is released by the last decrementer once its continuations are
       queued; a free before that would recycle the slot under it. */
    ASSERT(__atomic_load_n(&s->done, __ATOMIC_ACQUIRE) != 0);
    ASSERT(__atomic_load_n(&pool->counters_live, __ATOMIC_RELAXED) > 0);
    __atomic_fetch_sub(&pool->counters_live, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&s->state, 0, __ATOMIC_RELEASE);
}

b32 jobs_counter_dec_gen(JobCounter* c, u32 gen) {
    ASSERT(c != NULL);
    JobCounterSlot* s = &c->pool->counters[c->index];
    if (__atomic_load_n(&s->gen, __ATOMIC_RELAXED) != gen) {
        /* Freed and recycled since this job was submitted. Release cannot undo
           a slot it no longer owns, so it does nothing; debug names the bug. */
        ASSERT(!"job counter decremented after it was freed (stale generation)");
        return 0;
    }
    const u32 prev = __atomic_fetch_sub(&s->count, 1, __ATOMIC_ACQ_REL);
    ASSERT(prev > 0); /* over-decrement: more decs than the count promised */
    return prev == 1;
}

/* ---- continuations ---- */

/* Runs on the last decrementer, after the fetch_sub saw zero. Every earlier
   job's writes are visible here (the acquire half of the decrement). ctx is
   the context of the thread that actually executed the last job. */
void jobs_counter_queue_deps(JobCounter* c, ThreadCtx* ctx) {
    JobCounterSlot* s = &c->pool->counters[c->index];
    const u32 len = __atomic_load_n(&s->deps_len, __ATOMIC_ACQUIRE);
    for (u32 i = 0; i < len; ++i) {
        const JobDep* d = &s->deps[i];
        Job j;
        mem_zero(&j, sizeof j);
        j.fn = d->fn;
        j.prio = d->prio;
        j.size = d->size;
        if (d->size != 0) mem_copy(j.payload, d->payload, d->size);

        /* A full queue must not lose a continuation: run it here, on the
           decrementer. The thread is already inside a job, so this is nesting. */
        if (!jobs_pool_push(c->pool, ctx, &j)) {
            if (j.fn != NULL) j.fn(ctx, j.size != 0 ? j.payload : NULL);
        }
    }
    s->deps_len = 0;
    /* Release: the waiter's acquire is the done check in jobs_wait, so it sees
       the continuation jobs are queued before it returns. */
    __atomic_store_n(&s->done, 1, __ATOMIC_RELEASE);
}

/* ---- public API ---- */

JobCounter* job_counter_create(Jobs* js, u32 expected) {
    ASSERT(js != NULL);
    ASSERT(expected > 0);
    return jobs_counter_claim(&js->frame, expected);
}

void job_counter_free(JobCounter* c) {
    if (c == NULL) return;
    jobs_counter_release(c);
}

u32 job_counter_count(const JobCounter* c) {
    ASSERT(c != NULL);
    const JobCounterSlot* s = &c->pool->counters[c->index];
    return __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
}

void job_counter_dec(JobCounter* c) {
    ASSERT(c != NULL);
    if (jobs_counter_dec_gen(c, c->gen)) jobs_counter_queue_deps(c, platform_thread_ctx());
}

b32 job_submit_after(JobCounter* c, JobFn fn, const void* payload, usize size) {
    ASSERT(c != NULL);
    ASSERT(fn != NULL);
    if (size > JOBS_PAYLOAD_MAX) return 0;

    JobCounterSlot* s = &c->pool->counters[c->index];
    if (__atomic_load_n(&s->count, __ATOMIC_ACQUIRE) == 0) return 0;

    /* Registration happens before the decrementing jobs are submitted, so a
       plain load and store is enough; the release publishes the entry to the
       last decrementer, whose acquire is the fetch_sub that reaches zero. */
    const u32 len = s->deps_len;
    if (len >= JOBS_DEPS_MAX) return 0;
    JobDep* d = &s->deps[len];
    d->fn = fn;
    d->size = (u32)size;
    d->prio = JOB_PRIO_HIGH;
    if (size != 0 && payload != NULL) {
        mem_copy(d->payload, payload, size);
    } else {
        mem_zero(d->payload, JOBS_PAYLOAD_MAX);
    }
    __atomic_store_n(&s->deps_len, len + 1, __ATOMIC_RELEASE);
    return 1;
}

/* ---- waiting ---- */

enum { JOBS_WAIT_PARK_MS = 1, JOBS_WAIT_SPIN_ITERS = 4096 };

/* True when this thread is inside a job this pool executed. The nesting
   counter is per thread, and the only way to be inside one of this pool's jobs
   is to own one of its deques, which is exactly the slot test. */
MAYBE_UNUSED static b32 jobs_thread_in_pool_job(const JobPool* pool) {
    ThreadCtx* ctx = platform_thread_ctx();
    if (ctx == NULL || ctx->job_depth == 0) return 0;
    return jobs_pool_own_slot(pool, ctx) != JOBS_NO_SLOT;
}

/* Zero is not enough: the last decrement happens before the job queues the
   continuations, so the wait is over only once `done` says so. Reading `done`
   with acquire makes the queued continuations visible too. */
static b32 jobs_counter_complete(const JobCounter* c) {
    const JobCounterSlot* s = &c->pool->counters[c->index];
    return __atomic_load_n(&s->count, __ATOMIC_ACQUIRE) == 0 &&
           __atomic_load_n(&s->done, __ATOMIC_ACQUIRE) != 0;
}

void jobs_wait(Jobs* js, ThreadCtx* ctx, JobCounter* c) {
    ASSERT(js != NULL);
    ASSERT(c != NULL);
    /* Running a job requires a context to hand it (scratch arenas, profiler
       ring, job depth): a thread that never installed one cannot help. */
    ASSERT(ctx != NULL);
    ASSERT(jobs_pool_own_slot(&js->frame, ctx) == JOBS_NO_SLOT ||
           ctx->job_depth == 0);
    /* Waiting from inside a job is forbidden: it risks a deadlock no worker
       count can break. */
    job_debug_assert_external(ctx);
    ASSERT(!jobs_thread_in_pool_job(&js->frame));
    ASSERT(!js->has_io || !jobs_thread_in_pool_job(&js->io));

    for (;;) {
        if (jobs_counter_complete(c)) return;
        /* Help both pools: the counter may be satisfied by IO work too, and an
           external thread owes nothing to either. */
        if (jobs_pool_run_one(&js->frame, ctx)) continue;
        if (js->has_io && jobs_pool_run_one(&js->io, ctx)) continue;

        /* Nothing queued anywhere while the counter is unsatisfied: a
           decrement is coming from a thread that already took its job. Poll
           briefly first: a wait that parks costs a scheduler round trip
           (~10-30 us on Windows), which would dominate a job's 100-200 ns
           overhead. Park only after the spin, so the common case is a few
           hundred nanoseconds and an idle pool still sleeps. */
        for (u32 i = 0; i < JOBS_WAIT_SPIN_ITERS; ++i) {
            if (jobs_counter_complete(c)) return;
            cpu_pause();
        }
        const u32 epoch = __atomic_load_n(&js->frame.epoch, __ATOMIC_RELAXED);
        if (!jobs_counter_complete(c)) platform_wait(&js->frame.epoch, epoch, JOBS_WAIT_PARK_MS);
    }
}

void jobs_wait_idle(Jobs* js, ThreadCtx* ctx) {
    ASSERT(js != NULL);
    if (ctx != NULL) {
        job_debug_assert_external(ctx);
        ASSERT(!jobs_thread_in_pool_job(&js->frame));
    }
    /* A job of one pool can submit into the other, so the two observations
       must be repeated until both are idle together. With ctx == NULL the
       caller cannot help; the pool's workers still drain the queues. */
    for (;;) {
        if (jobs_pool_idle(&js->frame) && (!js->has_io || jobs_pool_idle(&js->io))) return;
        if (ctx != NULL) {
            if (!jobs_pool_idle(&js->frame) && jobs_pool_run_one(&js->frame, ctx)) continue;
            if (js->has_io && !jobs_pool_idle(&js->io) &&
                jobs_pool_run_one(&js->io, ctx)) continue;
        }
        platform_yield();
    }
}

void jobs_stats(const Jobs* js, JobsStats* out) {
    ASSERT(js != NULL && out != NULL);
    out->workers = js->frame.worker_count;
    out->io_workers = js->io.worker_count;
    out->pending = __atomic_load_n(&js->frame.pending, __ATOMIC_RELAXED) +
                   __atomic_load_n(&js->io.pending, __ATOMIC_RELAXED);
    out->counters_live = __atomic_load_n(&js->frame.counters_live, __ATOMIC_RELAXED) +
                         __atomic_load_n(&js->io.counters_live, __ATOMIC_RELAXED);
    const u32 frame_live = __atomic_load_n(&js->frame.counters_live, __ATOMIC_RELAXED);
    const u32 io_live = __atomic_load_n(&js->io.counters_live, __ATOMIC_RELAXED);
    out->counters_free = (js->frame.counter_cap - frame_live) +
                         (js->io.counter_cap - io_live);
}
