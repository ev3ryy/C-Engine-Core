#include "jobs/jobs_internal.h"

#include "jobs/counter.h"
#include "jobs/job_debug.h"

/* parallel_for: split [0, n) into chunks, submit them to the frame pool behind
   one counter, then help until the counter reaches zero.

   Granularity: chunks aim at ~16 KB of items, so the per-job overhead (a cache
   line copy plus a decrement) stays negligible, with at least one chunk per
   worker and at least one per item. Each job's payload is {frame pointer, chunk
   index}: the frame lives on the caller's stack and is still valid when the
   jobs run, because the caller does not return until the counter reaches zero.

   The submitter helps between submissions instead of submitting everything and
   then waiting: a worker picking up chunk 0 while chunk 5 is still being queued
   is the point of the design. A failed submission (queue full) falls back to
   running that chunk here rather than dropping it.

   Called from inside a job, the range runs sequentially. Waiting from inside a
   job is forbidden, and a nested helping wait would let one job consume every
   worker — bounded sequential work is the safe answer. */

typedef struct PfFrame {
    ParallelFn fn;
    void*      user;
    usize             n;
    u32               chunks;
} PfFrame;

/* Job payload: the frame pointer plus the chunk index. */
typedef struct PfJob {
    PfFrame* frame;
    u32      index;
    u32      pad;
} PfJob;

STATIC_ASSERT(sizeof(PfJob) <= JOBS_PAYLOAD_MAX, "a chunk job fits the inline payload");

static void pf_range(const PfFrame* pf, u32 i, usize* begin, usize* end) {
    const usize base = pf->n / pf->chunks;
    const usize extra = pf->n % pf->chunks;
    const usize b = (usize)i * base + ((usize)i < extra ? (usize)i : extra);
    *begin = b;
    *end = b + base + ((usize)i < extra ? 1u : 0u);
}

static void pf_chunk(ThreadCtx* ctx, void* payload) {
    const PfJob* j = (const PfJob*)payload;
    PfFrame* pf = j->frame;
    usize begin;
    usize end;
    pf_range(pf, j->index, &begin, &end);
    pf->fn(ctx, pf->user, begin, end);
}

void parallel_for(Jobs* js, ThreadCtx* ctx, usize n, usize item_size, ParallelFn fn, void* arg) {
    ASSERT(js != NULL);
    ASSERT(fn != NULL);
    if (n == 0) return;

    /* Inside a job: sequential, for the reason in the header comment. */
    if (ctx != NULL && ctx->job_depth != 0) {
        fn(ctx, arg, 0, n);
        return;
    }

    const u32 workers = js->frame.worker_count + 1; /* +1: the caller helps */
    const usize raw_per_chunk = (16 * 1024) / (item_size != 0 ? item_size : 1);
    const usize per_chunk = raw_per_chunk != 0 ? raw_per_chunk : 1;
    usize chunks = 1 + (n - 1) / per_chunk;
    if (chunks < (usize)workers) chunks = workers;
    if (chunks > 256) chunks = 256;
    if (chunks > n) chunks = n;

    PfFrame pf;
    pf.fn = fn;
    pf.user = arg;
    pf.n = n;
    pf.chunks = (u32)chunks;

    JobCounter* c = job_counter_create(js, (u32)chunks);
    if (c == NULL) {
        /* No counter left: run the whole range here rather than drop work (the
           synchronous fallback rule the injector also follows). */
        fn(ctx, arg, 0, n);
        return;
    }

    for (u32 i = 0; i < pf.chunks; ++i) {
        PfJob j;
        j.frame = &pf;
        j.index = i;
        j.pad = 0;
        if (job_submit_counted(js, c, pf_chunk, &j, sizeof j, JOB_PRIO_HIGH)) continue;
        /* Queue full: run this chunk here instead of losing it, and still
           decrement the counter so the wait below can finish. */
        pf_chunk(ctx, &j);
        job_counter_dec(c);
    }
    jobs_wait(js, ctx, c);
    job_counter_free(c);
}
