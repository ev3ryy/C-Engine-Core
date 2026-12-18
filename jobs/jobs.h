#ifndef JOBS_JOBS_H
#define JOBS_JOBS_H

#include "base/allocator.h"
#include "base/compiler.h"
#include "base/types.h"
#include "platform/thread.h"

/* Job system (ARCHITECTURE section 2, ROADMAP M5).

   The pool is an explicit object, not a process singleton: every call takes
   the Jobs* it works on. CLAUDE.md section 5 forbids global mutable state, and
   the slot map settled the same tension the same way (the queue lives in the
   map). The ROADMAP's sketch omitted the parameter; user-approved at M5.

   A job is one cache line: fn, an inline payload copy and the counter it
   decrements. The payload is copied into the job (up to JOBS_PAYLOAD_MAX
   bytes), so a payload on the submitter's stack is safe and parallel_for needs
   no allocation. Larger data travels by pointer *inside* the payload.

   A job never waits inside itself; waiting is allowed only from external
   threads and must be helping (the thread runs other jobs). A job runs on the
   thread that took it, with that thread's ThreadCtx, and nesting is tracked in
   ThreadCtx.job_depth so debug builds can assert the rule (job_debug.h).

   Two pools: frame work (frame cores, the P-cores on a hybrid part) and a
   small IO pool (E-cores when the topology reports any). They share the code
   and the counter table but have separate deques, injectors and workers, so a
   long IO job cannot starve the frame (ROADMAP M5 risks: no priority
   inversion). */

typedef struct Jobs Jobs;
typedef struct JobPool JobPool;
typedef struct JobCounter JobCounter;

/* Runs on the executing thread; payload points at the job's inline copy (NULL
   when the job was submitted with size 0). */
typedef void (*JobFn)(ThreadCtx* ctx, void* payload);

/* Chunk body of parallel_for: the half-open item range [begin, end). */
typedef void (*ParallelFn)(ThreadCtx* ctx, void* arg, usize begin, usize end);

#define JOBS_PAYLOAD_MAX 32 /* bytes copied into the job */
#define JOBS_MAX_WORKERS 32 /* workers per pool */
#define JOBS_MAX_TOTAL_WORKERS 64
#define JOBS_MAX_COUNTERS 4096 /* per pool; one cache line each */
#define JOBS_DEPS_MAX 8        /* continuations one counter can hold */

enum {
    JOB_PRIO_HIGH = 0, /* frame work */
    JOB_PRIO_LOW = 1,  /* background work */
    JOB_PRIO_COUNT = 2,
};

/* One cache line: fn, the counter to decrement when done, an inline payload
   copy and the counter's generation (a JobCounter* alone would not fit next to
   32 payload bytes, and a stale generation must be detectable anyway). */
typedef struct Job {
    JobFn       fn;
    JobCounter* counter; /* decremented after the run; NULL when none */
    u32         size;    /* payload bytes copied */
    u32         prio;
    u32         gen; /* generation of `counter` at submit time */
    u32         pad;
    u8          payload[JOBS_PAYLOAD_MAX];
} Job;

STATIC_ASSERT(sizeof(Job) == CACHE_LINE, "a job occupies one cache line");

typedef struct JobsConfig {
    u32 workers;    /* frame workers; 0 = physical cores - 1, at least 1 */
    u32 io_workers; /* IO pool workers; 0 disables the pool */
    u32 deque_cap;  /* per worker, power of two */
    u32 injector_cap; /* per priority, power of two */
    u32 max_counters;
    u32 spin_iters; /* idle spins before a worker parks */
    usize scratch_reserve; /* per worker ThreadCtx; address space only */
    usize frame_reserve;
} JobsConfig;

JobsConfig jobs_config_default(void);

/* Takes the pool's memory from a and keeps it until shutdown. Workers are
   started here; each one owns a ThreadCtx (scratch + frame arenas) that dies
   with the pool. NULL when an allocation fails or the config is invalid. */
Jobs* jobs_init(Allocator* a, const JobsConfig* cfg);

/* Drains every outstanding job (the calling thread helps), then stops and
   joins the workers. No submission is allowed once it starts. */
void jobs_shutdown(Jobs* js);

/* Queues a copy of the payload. Returns 1 when queued, 0 when the injector is
   full and nothing was queued: the caller still owns the work and may call
   job_run_inline. Running inline here would silently execute on the caller's
   stack, so the return value lets the caller decide. */
b32 job_submit(Jobs* js, JobFn fn, const void* payload, usize size, u32 prio);

/* As job_submit, and the job decrements `c` after it ran (a counted job): the
   dependency lives on the counter, so the submitter waits on the counter, not
   on the queue. The counter must have been created with expected > 0 and the
   caller must not free it before the count reaches zero. */
b32 job_submit_counted(Jobs* js, JobCounter* c, JobFn fn, const void* payload, usize size,
                       u32 prio);

/* The IO pool (background work: file loads, decompression). Same return rule. */
b32 job_submit_io(Jobs* js, JobFn fn, const void* payload, usize size);
b32 job_submit_io_counted(Jobs* js, JobCounter* c, JobFn fn, const void* payload, usize size);

/* A counted submission that was refused (queue full) still owes the counter a
   decrement, or the waiter hangs. This runs fn inline and decrements c, so the
   lost path is the same code with a shorter queue: use it in the `if
   (!job_submit_counted(...))` branch. */
void job_fallback_counted(ThreadCtx* ctx, JobCounter* c, JobFn fn, const void* payload);

/* The IO pool (background work: file loads, decompression). Same return rule. */
b32 job_submit_io(Jobs* js, JobFn fn, const void* payload, usize size);

/* Runs the job on the calling thread now. No copy: payload must stay valid for
   the duration of the call (it does by definition). */
void job_run_inline(ThreadCtx* ctx, JobFn fn, void* payload);

/* Counters count down `expected` times. The last decrement queues the
   continuations registered with job_submit_after (in registration order).
   Register continuations before submitting the jobs that decrement; a
   continuation registered after the count reached zero is refused. A changed
   generation (the counter was freed and reused) makes a late decrement a
   no-op in debug and a corrupt one in release, exactly like a dangling
   handle elsewhere in the core: the contract is to wait before freeing. */
JobCounter* job_counter_create(Jobs* js, u32 expected);

/* Registers one continuation; false when the counter already holds
   JOBS_DEPS_MAX or has already completed. */
b32 job_submit_after(JobCounter* c, JobFn fn, const void* payload, usize size);

/* Manual decrement, for jobs that carry a counter pointer in their payload
   instead of using job_submit_after's automatic one. */
void job_counter_dec(JobCounter* c);

/* Remaining decrements. */
u32 job_counter_count(const JobCounter* c);

/* Returns the counter to the pool (bumps its generation). Only after every
   decrement happened; ASSERTs otherwise. */
void job_counter_free(JobCounter* c);

/* External threads only (CLAUDE.md section 5): waits for the counter while
   running other jobs, so the pool keeps making progress. ctx is the caller's
   own ThreadCtx and is handed to every job it runs — waiting without one would
   run jobs that cannot allocate scratch, so NULL is refused. */
void jobs_wait(Jobs* js, ThreadCtx* ctx, JobCounter* c);

/* Same, until no job of either pool is outstanding. Testing and shutdown
   diagnostics; the frame barrier uses jobs_wait on a known counter. ctx is the
   caller's, as for jobs_wait. */
void jobs_wait_idle(Jobs* js, ThreadCtx* ctx);

/* Splits [0, n) into chunks, submits them to the frame pool and helps until
   all of them ran. Callable from a job (it then helps without parking, which
   is bounded work, not a wait) and from an external thread. n == 0 is a no-op.
   item_size is the byte size of one item and only influences granularity. */
void parallel_for(Jobs* js, ThreadCtx* ctx, usize n, usize item_size, ParallelFn fn, void* arg);

typedef struct JobsStats {
    u32 workers;
    u32 io_workers;
    u32 pending;     /* jobs queued or running, both pools */
    u32 counters_live;
    u32 counters_free;
} JobsStats;

void jobs_stats(const Jobs* js, JobsStats* out);

#endif
