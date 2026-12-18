#ifndef JOBS_INJECTOR_H
#define JOBS_INJECTOR_H

#include "base/assert.h"
#include "base/compiler.h"
#include "base/mem.h"
#include "base/types.h"
#include "jobs/jobs.h"

/* Bounded MPMC queue: how external threads and jobs that do not own a deque
   hand work to a pool (ARCHITECTURE section 2). One ring per priority, so a
   frame job never waits behind a background flood.

   Vyukov's bounded MPMC queue: every slot carries a sequence number that is
   both its reservation token and its ready flag, so both sides claim a slot
   with one CAS and never take a lock. `seq == pos` means the slot is free for
   the producer at position pos; `seq == pos + 1` means the consumer at pos
   finds it filled; consumption leaves `pos + cap`, freeing it for the next
   producer. Positions are u32 and all comparisons take the difference in
   signed form, which is what makes the wrap correct without a 64-bit counter.

   Overflow policy: refuse. The submitter gets 0 and owns the work again; a
   dropped job is worse than a synchronous fallback (ROADMAP M5 risks), and
   overwriting would make loss undetectable. */

/* The slot is padded to exactly two cache lines: the sequence word and the job
   never share a line with the neighbouring slot, so a producer writing slot i
   does not invalidate the consumer reading slot i-1. */
typedef struct InjectorSlot {
    u32 seq; /* atomic: reservation token and ready flag */
    u32 pad[15];
    Job job;
} InjectorSlot;

STATIC_ASSERT(sizeof(InjectorSlot) == 2 * CACHE_LINE,
              "one slot per cache-line pair: producers and consumers never share a line");

typedef struct JobInjector {
    InjectorSlot* slots;
    u32           cap; /* power of two */
    u32           mask;
    /* Separate lines: producers bump one word, the consumer the other. */
    _Alignas(CACHE_LINE) u32 enqueue_pos; /* atomic */
    _Alignas(CACHE_LINE) u32 dequeue_pos; /* atomic */
} JobInjector;

/* The caller supplies the slots, so a pool allocates one block for all rings.
   Slot i starts with seq = i, which marks it free for position i. */
static inline void job_injector_init(JobInjector* q, InjectorSlot* slots, u32 cap) {
    ASSERT(mem_is_pow2(cap));
    ASSERT(cap >= 2);
    q->slots = slots;
    q->cap = cap;
    q->mask = cap - 1;
    q->enqueue_pos = 0;
    q->dequeue_pos = 0;
    for (u32 i = 0; i < cap; ++i) {
        q->slots[i].seq = i;
    }
}

/* False when the ring is full; the job was not queued. */
static inline b32 job_injector_push(JobInjector* q, const Job* j) {
    u32 pos = __atomic_load_n(&q->enqueue_pos, __ATOMIC_RELAXED);
    for (;;) {
        InjectorSlot* s = &q->slots[pos & q->mask];
        const u32 seq = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        const i32 diff = (i32)seq - (i32)pos;

        if (diff == 0) {
            u32 expected = pos;
            /* Relaxed: the slot's seq is the only thing claimed, and the job
               write below is published by the release store of seq. */
            if (__atomic_compare_exchange_n(&q->enqueue_pos, &expected, pos + 1, 0,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                s->job = *j;
                /* Release: hands the filled slot to a consumer that sees seq
                   == pos + 1 (its acquire load). */
                __atomic_store_n(&s->seq, pos + 1, __ATOMIC_RELEASE);
                return 1;
            }
            pos = expected; /* another producer moved on */
        } else if (diff < 0) {
            return 0; /* full: this slot still belongs to an older lap */
        } else {
            pos = __atomic_load_n(&q->enqueue_pos, __ATOMIC_RELAXED);
        }
    }
}

/* False when the ring is empty. */
static inline b32 job_injector_pop(JobInjector* q, Job* out) {
    u32 pos = __atomic_load_n(&q->dequeue_pos, __ATOMIC_RELAXED);
    for (;;) {
        InjectorSlot* s = &q->slots[pos & q->mask];
        const u32 seq = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        const i32 diff = (i32)seq - (i32)(pos + 1);

        if (diff == 0) {
            u32 expected = pos;
            if (__atomic_compare_exchange_n(&q->dequeue_pos, &expected, pos + 1, 0,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                *out = s->job;
                /* Release: the slot is free for the producer of lap
                   pos + cap, whose acquire load sees this value. */
                __atomic_store_n(&s->seq, pos + q->cap, __ATOMIC_RELEASE);
                return 1;
            }
            pos = expected; /* another consumer won */
        } else if (diff < 0) {
            return 0; /* empty */
        } else {
            pos = __atomic_load_n(&q->dequeue_pos, __ATOMIC_RELAXED);
        }
    }
}

/* Approximate: a concurrent push or pop makes it off by one, which only the
   tests and diagnostics here read. */
static inline u32 job_injector_len(const JobInjector* q) {
    const u32 e = __atomic_load_n((u32*)&q->enqueue_pos, __ATOMIC_RELAXED);
    const u32 d = __atomic_load_n((u32*)&q->dequeue_pos, __ATOMIC_RELAXED);
    return e - d;
}

#endif
