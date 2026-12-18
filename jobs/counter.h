#ifndef JOBS_COUNTER_H
#define JOBS_COUNTER_H

#include "jobs/jobs_internal.h"

/* Counter table mechanics (ROADMAP M5): the table, claim/release and the single
   decrement. jobs.c owns the public API and parallel_for.c goes through it; the
   table exists separately so jobs.c's setup/teardown does not have to know the
   slot layout. */

void        jobs_counter_table_init(JobPool* pool, Allocator* a, u32 max);
void        jobs_counter_table_destroy(JobPool* pool);
JobCounter* jobs_counter_claim(JobPool* pool, u32 expected);
void        jobs_counter_release(JobCounter* c);

/* One decrement; true when this call brought the count to zero, in which case
   the caller queues the continuations. A stale generation asserts in debug and
   is a no-op in release. */
b32 jobs_counter_dec_gen(JobCounter* c, u32 gen);

#endif
