#ifndef JOBS_COUNTER_H
#define JOBS_COUNTER_H

#include "jobs/jobs_internal.h"

/* Counter table mechanics: the table, claim/release and the single decrement.
   Public jobs entry points live in counter.c and go through this header; the
   table exists separately so jobs.c's setup/teardown does not have to know the
   slot layout. */

void        jobs_counter_table_init(JobPool* pool, Allocator* a, u32 max);
void        jobs_counter_table_destroy(JobPool* pool);
JobCounter* jobs_counter_claim(JobPool* pool, u32 expected);
void        jobs_counter_release(JobCounter* c);

/* One decrement; true when this call brought the count to zero, in which case
   the caller queues the continuations with the context it is actually running
   on. A stale generation asserts in debug and is a no-op in release. */
b32 jobs_counter_dec_gen(JobCounter* c, u32 gen);

/* Runs registered continuations after the count reached zero (or queues them;
   a full queue falls back to inline execution). ctx is the executing context. */
void jobs_counter_queue_deps(JobCounter* c, ThreadCtx* ctx);

#endif
