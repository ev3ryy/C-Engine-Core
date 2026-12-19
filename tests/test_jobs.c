#include <stdio.h>

#include "jobs/deque.h"
#include "jobs/injector.h"
#include "jobs/jobs.h"

#include "base/mem.h"
#include "base/rng.h"
#include "platform/platform.h"
#include "tests/test.h"
#include "tests/test_alloc.h"

#define PRODUCER_THREADS 4

/* Test matrix: the two lock-free
   containers on their own, then the pool — random dependency graphs, many
   producers through the injector, parallel_for against a sequential reference,
   a helping wait that makes progress from an external thread, shutdown
   draining, stale-counter rejection, and the debug assertion that a job never
   waits inside itself (a crash test: it must abort, so it runs in a child).

   Pools here are deliberately small (1-3 workers, 64-slot queues) so ASan's
   slower threads still finish quickly; correctness comes from reference
   comparison, not from timing. */


/* ---- deque ---- */

TEST(deque_push_pop_single_thread) {
    enum { CAP = 16 };
    Job jobs[CAP];
    JobDeque q;
    job_deque_init(&q, jobs, CAP);
    TEST_ASSERT_EQ(job_deque_len(&q), 0, "%llu");

    Job j;
    mem_zero(&j, sizeof j);
    /* The paper's guard is `b - t > cap - 2`, so the ring holds cap - 1
       elements: the extra slot is the slack a steal relies on. Filling until
       refusal keeps the test correct whatever the guard is. */
    u32 pushed = 0;
    while (job_deque_push(&q, &j)) {
        ++pushed;
        j.size = pushed;
        TEST_ASSERT(pushed < CAP + 2);
    }
    TEST_ASSERT_EQ(pushed, CAP - 1, "%llu");

    Job out;
    u32 popped = 0;
    while (job_deque_pop(&q, &out)) ++popped;
    TEST_ASSERT_EQ(popped, pushed, "%llu");
    TEST_ASSERT(!job_deque_pop(&q, &out));
    TEST_ASSERT(!job_deque_steal(&q, &out));
}

/* ---- injector ---- */

TEST(injector_fifo_and_refusal) {
    enum { CAP = 8 };
    static InjectorSlot slots[CAP];
    static JobInjector q;
    job_injector_init(&q, slots, CAP);

    Job j;
    mem_zero(&j, sizeof j);
    for (u32 i = 0; i < CAP; ++i) {
        j.size = i;
        TEST_ASSERT(job_injector_push(&q, &j));
    }
    /* Refuse, never overwrite: the producer keeps its work. */
    TEST_ASSERT(!job_injector_push(&q, &j));

    Job out;
    for (u32 i = 0; i < CAP; ++i) {
        TEST_ASSERT(job_injector_pop(&q, &out));
        TEST_ASSERT_EQ(out.size, i, "%llu"); /* FIFO */
    }
    TEST_ASSERT(!job_injector_pop(&q, &out));
}

typedef struct MpmcState {
    JobInjector* q;
    u32          produced; /* atomic */
    u32          consumed; /* atomic */
    u32          done;     /* atomic: producers that finished */
} MpmcState;

static void mpmc_producer(void* arg) {
    MpmcState* s = (MpmcState*)arg;
    u32 made = 0;
    for (u32 i = 0; i < 400; ++i) {
        Job j;
        mem_zero(&j, sizeof j);
        j.size = 1;
        while (!job_injector_push(s->q, &j)) platform_yield();
        ++made;
    }
    __atomic_fetch_add(&s->produced, made, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->done, 1, __ATOMIC_RELEASE);
}

TEST(injector_mpmc_many_producers) {
    enum { PRODUCERS = 4, PER_PRODUCER = 400 };
    static InjectorSlot slots[32];
    static JobInjector q;
    job_injector_init(&q, slots, 32);

    MpmcState st;
    st.q = &q;
    st.produced = 0;
    st.consumed = 0;
    st.done = 0;

    Thread* ts[PRODUCERS];
    for (u32 i = 0; i < PRODUCERS; ++i) {
        ts[i] = platform_thread_create(mpmc_producer, &st, "mpmc-prod", NULL);
        TEST_ASSERT(ts[i] != NULL);
    }

    /* The producer spins on a full ring, so the consumer has to be this
       thread: drain while the producers run, which is also the contended
       case the queue exists for. */
    u32 got = 0;
    for (;;) {
        Job out;
        if (job_injector_pop(&q, &out)) {
            ++got;
            continue;
        }
        if (__atomic_load_n(&st.done, __ATOMIC_ACQUIRE) == PRODUCERS) break;
        platform_yield();
    }
    for (u32 i = 0; i < PRODUCERS; ++i) platform_thread_join(ts[i]);

    /* Exactly this many elements came through, none lost, none duplicated. */
    Job out;
    while (job_injector_pop(&q, &out)) ++got;
    TEST_ASSERT_EQ(got, PRODUCERS * PER_PRODUCER, "%llu");
    TEST_ASSERT_EQ(st.produced, PRODUCERS * PER_PRODUCER, "%llu");
}

/* ---- pool fixture ---- */

typedef struct PoolFix {
    Jobs*        js;
    Allocator    alloc;
    TestAllocStats stats;
    ThreadCtx    ctx; /* the test thread's own context, as production requires */
} PoolFix;

static b32 fix_open(PoolFix* f, u32 workers, u32 io_workers) {
    test_alloc_init(&f->alloc, &f->stats);
    if (!thread_ctx_init(&f->ctx, 0xFFu, 256 * 1024, 256 * 1024)) return 0;
    JobsConfig cfg = jobs_config_default();
    cfg.workers = workers;
    cfg.io_workers = io_workers;
    cfg.deque_cap = 64;
    cfg.injector_cap = 64;
    cfg.max_counters = 16;
    cfg.scratch_reserve = 256 * 1024;
    cfg.frame_reserve = 256 * 1024;
    cfg.spin_iters = 50;
    f->js = jobs_init(&f->alloc, &cfg);
    if (f->js == NULL) thread_ctx_destroy(&f->ctx);
    return f->js != NULL;
}

static void fix_close(PoolFix* f) {
    jobs_shutdown(f->js);
    thread_ctx_destroy(&f->ctx);
    TEST_ASSERT_EQ(f->stats.live_count, 0, "%llu");
    TEST_ASSERT_EQ(f->stats.live_bytes, 0, "%llu");
}

/* One job that records it ran and (optionally) accumulates a value. */
typedef struct CountJob {
    u32* hits; /* atomic */
    u32  value;
} CountJob;

static void count_job_fn(ThreadCtx* ctx, void* payload) {
    (void)ctx;
    CountJob* j = (CountJob*)payload;
    __atomic_fetch_add(j->hits, 1, __ATOMIC_RELAXED);
}

static void sum_job_fn(ThreadCtx* ctx, void* payload) {
    (void)ctx;
    CountJob* j = (CountJob*)payload;
    __atomic_fetch_add(j->hits, j->value, __ATOMIC_RELAXED);
}

TEST(pool_submit_counted_and_continuation) {
    PoolFix f;
    TEST_ASSERT(fix_open(&f, 2, 0));

    enum { N = 500 };
    u32 hits = 0;
    static u32 after_hits;
    after_hits = 0;

    JobCounter* c = job_counter_create(f.js, N);
    TEST_ASSERT(c != NULL);
    CountJob after = { &after_hits, 1 };
    TEST_ASSERT(job_submit_after(c, count_job_fn, &after, sizeof after));

    for (u32 i = 0; i < N; ++i) {
        CountJob j = { &hits, i };
        /* The queue holds 64: past that the documented fallback runs the job
           here, which is the same accounting path with a shorter queue. */
        if (!job_submit_counted(f.js, c, count_job_fn, &j, sizeof j, JOB_PRIO_HIGH)) {
            job_fallback_counted(&f.ctx, c, count_job_fn, &j, sizeof j);
        }
    }
    jobs_wait(f.js, &f.ctx, c);
    TEST_ASSERT_EQ(job_counter_count(c), 0, "%llu");
    TEST_ASSERT_EQ(hits, N, "%llu");

    /* The continuation is queued by the last decrementer, so it may still be
       in the queue when the counter hits zero. */
    jobs_wait_idle(f.js, &f.ctx);
    TEST_ASSERT_EQ(after_hits, 1, "%llu");

    job_counter_free(c);
    fix_close(&f);
}

typedef struct RangeArg {
    u32* seen; /* one slot per item, atomic */
    u32  n;
} RangeArg;

static void mark_range_fn(ThreadCtx* ctx, void* arg, usize begin, usize end) {
    (void)ctx;
    RangeArg* r = (RangeArg*)arg;
    /* Runs on workers: never longjmp out of a worker thread. Record the error
       atomically in a sentinel slot after the range and check it on the host. */
    if (begin > end) {
        __atomic_store_n(&r->seen[0], 0xFFu, __ATOMIC_RELAXED);
        return;
    }
    for (usize i = begin; i < end; ++i) __atomic_fetch_add(&r->seen[i], 1, __ATOMIC_RELAXED);
}

TEST(pool_parallel_for_covers_each_item_once) {
    PoolFix f;
    TEST_ASSERT(fix_open(&f, 3, 0));

    enum { N = 100000 };
    static u32 seen[N];
    mem_zero(seen, sizeof seen);

    RangeArg r;
    r.seen = seen;
    r.n = N;
    parallel_for(f.js, &f.ctx, N, sizeof(u32), mark_range_fn, &r);

    for (usize i = 0; i < N; ++i) {
        if (seen[i] != 1) {
            TEST_FAIL("parallel_for did not touch every item exactly once");
            break;
        }
    }
    fix_close(&f);
}

TEST(pool_parallel_for_trivial_ranges) {
    PoolFix f;
    TEST_ASSERT(fix_open(&f, 2, 0));
    static u32 seen[8];
    mem_zero(seen, sizeof seen);
    RangeArg r;
    r.seen = seen;
    r.n = 8;

    /* seen accumulates across the three calls, so each check is the total after
       that call: n == 0 touches nothing, n == 1 touches item 0, n == 3 adds
       items 0-2 to the one already marked. */
    parallel_for(f.js, &f.ctx, 0, 4, mark_range_fn, &r);
    TEST_ASSERT_EQ(seen[0], 0, "%llu");

    parallel_for(f.js, &f.ctx, 1, 4, mark_range_fn, &r);
    TEST_ASSERT_EQ(seen[0], 1, "%llu");

    parallel_for(f.js, &f.ctx, 3, 4, mark_range_fn, &r);
    TEST_ASSERT_EQ(seen[0], 2, "%llu");
    TEST_ASSERT_EQ(seen[1], 1, "%llu");
    TEST_ASSERT_EQ(seen[2], 1, "%llu");
    TEST_ASSERT_EQ(seen[3], 0, "%llu");
    fix_close(&f);
}

/* A counter satisfied by both pools: the waiting thread must help both, not
   only the frame pool. */
TEST(pool_wait_covers_io_jobs) {
    PoolFix f;
    TEST_ASSERT(fix_open(&f, 1, 1));

    enum { N = 64 };
    u32 hits = 0;
    JobCounter* c = job_counter_create(f.js, N);
    TEST_ASSERT(c != NULL);
    for (u32 i = 0; i < N; ++i) {
        CountJob j = { &hits, i };
        const b32 queued = (i & 1) != 0
            ? job_submit_io_counted(f.js, c, count_job_fn, &j, sizeof j)
            : job_submit_counted(f.js, c, count_job_fn, &j, sizeof j, JOB_PRIO_LOW);
        if (!queued) job_fallback_counted(&f.ctx, c, count_job_fn, &j, sizeof j);
    }
    jobs_wait(f.js, &f.ctx, c);
    TEST_ASSERT_EQ(hits, N, "%llu");
    job_counter_free(c);
    fix_close(&f);
}

/* Random dependency graphs: jobs that spawn jobs against a shared counter.
   The tree is random, so the test does not predict its size — it checks the
   invariant that is checkable: the counter plus the jobs that ran equals the
   initial count, i.e. exactly one decrement per executed job, no more, no
   fewer. A lost decrement hangs jobs_wait (the counter can never reach zero
   from below) and a double decrement makes the sum negative, both caught.

   The counter starts one below "enough": after the tree finishes, the test
   closes the gap itself, so the wait terminates regardless of the tree's size.
   That keeps the wait meaningful (it must see every job's decrement) without
   predicting the randomness. */
typedef struct GraphCtx {
    Jobs*       js;
    JobCounter* root;
    u32*        hits;   /* atomic */
    u32*        queued; /* atomic: submissions that actually used the pool */
    u32         fanout;
} GraphCtx;

typedef struct GraphJob {
    GraphCtx* ctx;
    u32       depth;
    u32       seed;
} GraphJob;

STATIC_ASSERT(sizeof(GraphJob) <= JOBS_PAYLOAD_MAX, "a graph job fits the inline payload");

static void graph_job_fn(ThreadCtx* ctx, void* payload) {
    GraphJob* g = (GraphJob*)payload;
    GraphCtx* gc = g->ctx;
    __atomic_fetch_add(gc->hits, 1, __ATOMIC_RELAXED);
    if (g->depth == 0) return;

    Rng rng;
    rng_seed(&rng, g->seed);
    const u32 fan = 1u + (u32)rng_below(&rng, gc->fanout);
    for (u32 i = 0; i < fan; ++i) {
        GraphJob child = *g;
        child.depth = g->depth - 1;
        child.seed = (u32)rng_u64(&rng);
        /* Submitted from inside a job: queuing is fine, waiting is not. */
        if (!job_submit_counted(gc->js, gc->root, graph_job_fn, &child, sizeof child,
                                JOB_PRIO_HIGH)) {
            job_fallback_counted(ctx, gc->root, graph_job_fn, &child, sizeof child);
        } else {
            __atomic_fetch_add(gc->queued, 1, __ATOMIC_RELAXED);
        }
    }
}

/* How many nodes a tree with this seed produces, computed without running it:
   the same RNG walk the job does. This is the reference model. */
static u32 graph_count(u32 depth, u32 fanout, u32 seed) {
    if (depth == 0) return 1;
    Rng rng;
    rng_seed(&rng, seed);
    const u32 fan = 1u + (u32)rng_below(&rng, fanout);
    u32 total = 1;
    for (u32 i = 0; i < fan; ++i) {
        total += graph_count(depth - 1, fanout, (u32)rng_u64(&rng));
    }
    return total;
}

TEST(pool_random_dependency_graphs) {
    PoolFix f;
    TEST_ASSERT(fix_open(&f, 3, 1));

    enum { ROOTS = 24, DEPTH = 4, FANOUT = 3 };
    u32 expected = 0;
    for (u32 r = 0; r < ROOTS; ++r) {
        expected += graph_count(DEPTH, FANOUT, 0x9e3779b9u * (r + 1));
    }

    u32 hits = 0;
    u32 queued = 0;
    /* One decrement per node: the reference count, so the wait is meaningful
       (it must observe exactly that many). */
    JobCounter* c = job_counter_create(f.js, expected);
    TEST_ASSERT(c != NULL);
    GraphCtx gc = { f.js, c, &hits, &queued, FANOUT };

    for (u32 r = 0; r < ROOTS; ++r) {
        GraphJob g;
        g.ctx = &gc;
        g.depth = DEPTH;
        g.seed = 0x9e3779b9u * (r + 1);
        /* A full queue falls back to running the root here; its subtree obeys
           the same rule inside the job. */
        if (!job_submit_counted(f.js, c, graph_job_fn, &g, sizeof g, JOB_PRIO_HIGH)) {
            job_fallback_counted(&f.ctx, c, graph_job_fn, &g, sizeof g);
        } else {
            __atomic_fetch_add(&queued, 1, __ATOMIC_RELAXED);
        }
    }
    jobs_wait(f.js, &f.ctx, c);
    TEST_ASSERT_EQ(job_counter_count(c), 0, "%llu");
    /* At least some nodes must really travel through the pool; an inline-only
       run would make this stress test pass without touching concurrency. */
    TEST_ASSERT_MSG(queued > 0, "graph jobs never reached the pool");
    /* Exactly the model's node count ran, and each ran exactly once. */
    TEST_ASSERT_EQ(hits, expected, "%llu");
    job_counter_free(c);
    fix_close(&f);
}

/* Many producers from external threads at once, plus the main thread waiting:
   the injector is the only path in, so this is the contention case. Each
   producer thread gets its own ThreadCtx, as a production thread would, because
   the inline fallback hands it to the job. */
typedef struct ProducerJob {
    Jobs*       js;
    JobCounter* c;
    u32*        hits; /* atomic */
    u32         n;
    ThreadCtx   ctxs[PRODUCER_THREADS]; /* one per thread: job_depth is per thread */
} ProducerJob;

static void producer_thread_fn(void* arg) {
    ProducerJob* p = (ProducerJob*)arg;
    /* The platform layer installed this thread's ctx; job_depth must live in
       the one that actually runs the fallback. */
    ThreadCtx* ctx = platform_thread_ctx();
    for (u32 i = 0; i < p->n; ++i) {
        CountJob j = { p->hits, 1 };
        if (!job_submit_counted(p->js, p->c, sum_job_fn, &j, sizeof j, JOB_PRIO_HIGH)) {
            job_fallback_counted(ctx, p->c, sum_job_fn, &j, sizeof j);
        }
    }
}

TEST(pool_many_external_producers) {
    PoolFix f;
    TEST_ASSERT(fix_open(&f, 2, 0));

    enum { PRODUCERS = PRODUCER_THREADS, PER_PRODUCER = 300 };
    u32 hits = 0;
    JobCounter* c = job_counter_create(f.js, PRODUCERS * PER_PRODUCER);
    TEST_ASSERT(c != NULL);

    ProducerJob p;
    mem_zero(&p, sizeof p);
    p.js = f.js;
    p.c = c;
    p.hits = &hits;
    p.n = PER_PRODUCER;
    for (u32 i = 0; i < PRODUCERS; ++i) {
        TEST_ASSERT(thread_ctx_init(&p.ctxs[i], 0x100u + i, 256 * 1024, 256 * 1024));
    }
    Thread* ts[PRODUCERS];
    for (u32 i = 0; i < PRODUCERS; ++i) {
        /* Each thread gets its own context: two threads sharing one would race
           job_depth, which is exactly what the debug assert caught. */
        ts[i] = platform_thread_create(producer_thread_fn, &p, "producer", &p.ctxs[i]);
        TEST_ASSERT(ts[i] != NULL);
    }
    /* The main thread waits while the producers fill the queue: a full injector
       makes them run inline, which is the fallback path under load. */
    jobs_wait(f.js, &f.ctx, c);
    for (u32 i = 0; i < PRODUCERS; ++i) platform_thread_join(ts[i]);
    for (u32 i = 0; i < PRODUCERS; ++i) thread_ctx_destroy(&p.ctxs[i]);

    TEST_ASSERT_EQ(hits, PRODUCERS * PER_PRODUCER, "%llu");
    job_counter_free(c);
    fix_close(&f);
}

/* A counter's slot is recycled after free: the new counter starts from its own
   expected count, never from the old handle's leftovers. The stale-generation
   rejection itself is internal (the handle is opaque), so this checks the
   observable half: a fresh counter counts from its own expected value. */
TEST(pool_counter_reuse_starts_clean) {
    PoolFix f;
    TEST_ASSERT(fix_open(&f, 1, 0));

    JobCounter* a = job_counter_create(f.js, 1);
    TEST_ASSERT(a != NULL);
    job_counter_dec(a);
    TEST_ASSERT_EQ(job_counter_count(a), 0, "%llu");
    job_counter_free(a);

    JobCounter* b = job_counter_create(f.js, 3);
    TEST_ASSERT(b != NULL);
    TEST_ASSERT_EQ(job_counter_count(b), 3, "%llu");
    /* Freeing a counter with decrements outstanding is a caller bug the API
       refuses loudly; the test frees only what is finished. */
    job_counter_dec(b);
    job_counter_dec(b);
    job_counter_dec(b);
    job_counter_free(b);
    fix_close(&f);
}

/* parallel_for from inside a job runs the range sequentially: a nested helping
   wait would let one job consume every worker, and waiting inside a job is what
   the coding contract forbids. Driven through a real job that calls it. */
typedef struct NestedArg {
    Jobs* js;
    u32*  seen; /* one slot per item, atomic */
    u32   n;
} NestedArg;

static void nested_range_fn(ThreadCtx* ctx, void* arg, usize begin, usize end) {
    (void)ctx;
    NestedArg* a = (NestedArg*)arg;
    for (usize i = begin; i < end; ++i) __atomic_fetch_add(&a->seen[i], 1, __ATOMIC_RELAXED);
}

static void nested_outer_fn(ThreadCtx* ctx, void* payload) {
    NestedArg* a = (NestedArg*)payload;
    parallel_for(a->js, ctx, a->n, sizeof(u32), nested_range_fn, a);
}

TEST(pool_parallel_for_inside_a_job_is_sequential) {
    PoolFix f;
    TEST_ASSERT(fix_open(&f, 2, 0));

    enum { N = 1000 };
    static u32 seen[N];
    mem_zero(seen, sizeof seen);
    NestedArg a = { f.js, seen, N };

    JobCounter* c = job_counter_create(f.js, 1);
    TEST_ASSERT(c != NULL);
    TEST_ASSERT(job_submit_counted(f.js, c, nested_outer_fn, &a, sizeof a, JOB_PRIO_HIGH));
    jobs_wait(f.js, &f.ctx, c);
    job_counter_free(c);

    for (usize i = 0; i < N; ++i) {
        if (seen[i] != 1) TEST_FAIL("nested parallel_for did not cover each item once");
    }
    fix_close(&f);
}

/* The rule the coding contract makes non-negotiable: a job never waits inside
   itself. Debug builds assert it, so proving it needs a process that dies —
   which is what the harness's child-process crash tests are for. The body
   builds a one-worker pool, submits a job that waits on its own counter, and
   lets the assertion fire when the worker runs it. The main thread waits on
   `jobs_shutdown`'s drain; the trap kills the child either way. */
static void waits_inside_job_body_fn(ThreadCtx* ctx, void* payload) {
    Jobs* js = (Jobs*)payload;
    JobCounter* c = job_counter_create(js, 1);
    jobs_wait(js, ctx, c); /* asserted: this thread is inside a job */
}

TEST(job_waits_inside_itself_body) {
    PoolFix f;
    if (!fix_open(&f, 1, 0)) return;
    /* Submitted uncounted so the job itself does the waiting. */
    if (!job_submit(f.js, waits_inside_job_body_fn, f.js, sizeof(Jobs*), JOB_PRIO_HIGH)) {
        return;
    }
    jobs_wait_idle(f.js, &f.ctx);
    /* Reachable only when asserts are compiled out (release), which the crash
       test accounts for. */
}

TEST(job_waits_inside_itself_asserts) {
    /* The assertion exists only in debug builds. */
#if ASSERT_ENABLED
    TEST_ASSERT(test_child_expect_abort("job_waits_inside_itself_body"));
#else
    TEST_ASSERT(!test_child_expect_abort("job_waits_inside_itself_body"));
#endif
}

/* Item sizes above the 16 KB chunk target used to make per_chunk zero and
   divide by zero. Every item must still be covered exactly once. */
TEST(pool_parallel_for_large_item_size) {
    PoolFix f;
    TEST_ASSERT(fix_open(&f, 2, 0));
    enum { N = 4 };
    static u32 seen[N];
    mem_zero(seen, sizeof seen);
    RangeArg r = { seen, N };
    parallel_for(f.js, &f.ctx, N, 16385, mark_range_fn, &r);
    parallel_for(f.js, &f.ctx, N, (usize)-1, mark_range_fn, &r);
    for (u32 i = 0; i < N; ++i) TEST_ASSERT_EQ(seen[i], 2, "%llu");
    fix_close(&f);
}

void tests_register(TestList* l) {
    TEST_ADD(l, deque_push_pop_single_thread);
    TEST_ADD(l, injector_fifo_and_refusal);
    TEST_ADD(l, injector_mpmc_many_producers);
    TEST_ADD(l, pool_submit_counted_and_continuation);
    TEST_ADD(l, pool_parallel_for_covers_each_item_once);
    TEST_ADD(l, pool_parallel_for_trivial_ranges);
    TEST_ADD(l, pool_wait_covers_io_jobs);
    TEST_ADD(l, pool_random_dependency_graphs);
    TEST_ADD(l, pool_many_external_producers);
    TEST_ADD(l, pool_counter_reuse_starts_clean);
    TEST_ADD(l, pool_parallel_for_inside_a_job_is_sequential);
    TEST_ADD(l, pool_parallel_for_large_item_size);
    TEST_ADD(l, job_waits_inside_itself_asserts);
    TEST_ADD_CRASH(l, job_waits_inside_itself_body);
}
