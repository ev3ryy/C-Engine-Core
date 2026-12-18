#include "jobs/jobs.h"

#include "alloc/alloc.h"
#include "base/mem.h"
#include "platform/platform.h"
#include "tests/bench/bench.h"

/* M5 benchmarks (ROADMAP M5, ARCHITECTURE section 4):
   - an empty job's submit + execute against the 100-200 ns reference;
   - parallel_for's scaling against the one-worker time.

   The pool is the default size (physical cores - 1 workers, main helps), so
   the numbers describe the shipping configuration. The benchmark waits on a
   counter for every batch, which is what the frame does at the barrier. */

typedef struct BenchSubmit {
    Jobs*       js;
    ThreadCtx*  ctx;
    JobCounter* c;
} BenchSubmit;

static void empty_job_fn(ThreadCtx* ctx, void* payload) {
    (void)ctx;
    (void)payload;
}

/* Submits one job per iteration and waits every BENCH_BATCH jobs: a per-job
   round-trip (create, submit, park, free) would measure the scheduler, not the
   job cost ARCHITECTURE section 4 refers to. The batch is what a frame does:
   submit N jobs, wait once at the barrier. The wait drains the whole pool, not
   just the batch, or the next batch would race the previous one for workers. */
enum { BENCH_BATCH = 64 };

static void bench_submit_execute(void* arg, usize iters) {
    BenchSubmit* b = (BenchSubmit*)arg;
    usize done = 0;
    while (done < iters) {
        /* The last batch is short when iters is not a multiple of the batch
           size; sizing the counter to what is actually submitted keeps the
           wait finite (a counter created for 64 with 32 jobs never reaches
           zero, which is what hung this benchmark before it was fixed). */
        const u32 batch = (u32)((iters - done) < BENCH_BATCH ? (iters - done) : BENCH_BATCH);
        JobCounter* c = job_counter_create(b->js, batch);
        if (c == NULL) return;
        for (u32 i = 0; i < batch; ++i) {
            if (!job_submit_counted(b->js, c, empty_job_fn, NULL, 0, JOB_PRIO_HIGH)) {
                job_fallback_counted(b->ctx, c, empty_job_fn, NULL);
            }
        }
        jobs_wait(b->js, b->ctx, c);
        /* Every earlier batch's jobs may still be queued; a job's cost only
           means something once the pool is idle again. */
        jobs_wait_idle(b->js, b->ctx);
        job_counter_free(c);
        done += batch;
    }
}

typedef struct BenchPf {
    Jobs*      js;
    ThreadCtx* ctx;
    usize      n;
    u64        sum; /* sink */
} BenchPf;

/* A dependent hash, not a summation: a closed-form sum folds away at -O2 and
   the "0.00 ms" that results measures the optimizer, not the pool. Each step
   depends on the previous one, so no vectorizer can open it up. */
static u64 mix_item(u64 h, usize i) {
    h ^= (u64)i + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 29;
    return h;
}

static void hash_range_fn(ThreadCtx* ctx, void* arg, usize begin, usize end) {
    (void)ctx;
    BenchPf* p = (BenchPf*)arg;
    u64 h = 0;
    for (usize i = begin; i < end; ++i) h = mix_item(h, i);
    (void)__atomic_fetch_add(&p->sum, h, __ATOMIC_RELAXED);
}

static u64 hash_range_serial(usize n) {
    u64 h = 0;
    for (usize i = 0; i < n; ++i) h = mix_item(h, i);
    return h;
}

int main(void) {
    platform_init();

    AllocVmStats st;
    Allocator alloc = alloc_vm_create(&st);
    JobsConfig cfg = jobs_config_default();
    cfg.max_counters = 1024;
    Jobs* js = jobs_init(&alloc, &cfg);
    if (js == NULL) return 1;

    ThreadCtx ctx;
    if (!thread_ctx_init(&ctx, 0xFFFFu, 1 << 16, 1 << 16)) return 1;

    BenchSubmit b;
    b.js = js;
    b.ctx = &ctx;
    b.c = NULL;
    bench_report("job submit+execute (empty)", bench_submit_execute, &b, 20000, 200.0);

    /* Scaling (ROADMAP M5): the same work through the pool against one thread.
       Both sides hash the same range; the ratio is printed, not asserted,
       because only the reference machine makes it meaningful (ROADMAP 1.4).
       The hashes differ by construction (the parallel side XORs per-chunk
       hashes), so only the time is compared. */
    BenchPf p;
    p.js = js;
    p.ctx = &ctx;
    p.n = 50000000;
    p.sum = 0;

    /* Warm both paths once so the first-touch page faults are not attributed
       to whichever ran first. */
    parallel_for(js, &ctx, p.n / 10, sizeof(u64), hash_range_fn, &p);
    (void)hash_range_serial(p.n / 10);

    const u64 t0 = bench_now_ns();
    parallel_for(js, &ctx, p.n, sizeof(u64), hash_range_fn, &p);
    const u64 t1 = bench_now_ns();

    const u64 s0 = bench_now_ns();
    const u64 serial = hash_range_serial(p.n);
    const u64 s1 = bench_now_ns();

    JobsStats jst;
    jobs_stats(js, &jst);
    const f64 par_ms = (f64)(t1 - t0) / 1e6;
    const f64 seq_ms = (f64)(s1 - s0) / 1e6;
    printf("parallel_for %lu items, %u workers: %.2f ms\n", (unsigned long)p.n, jst.workers,
           par_ms);
    printf("sequential same range:            %.2f ms  speedup %.2fx\n", seq_ms,
           par_ms > 0.0 ? seq_ms / par_ms : 0.0);
    bench_sink(&serial);

    thread_ctx_destroy(&ctx);
    jobs_shutdown(js);
    platform_shutdown();
    return 0;
}
