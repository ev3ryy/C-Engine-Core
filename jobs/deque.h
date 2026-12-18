#ifndef JOBS_DEQUE_H
#define JOBS_DEQUE_H

#include "base/assert.h"
#include "base/compiler.h"
#include "base/mem.h"
#include "base/types.h"
#include "jobs/jobs.h"

/* Chase-Lev work-stealing deque (Chase and Lev, "Dynamic Circular Work-
   Stealing Deque", SPAA 2005), with the memory orders from Le et al.,
   "Correct and Efficient Work-Stealing for Weak Memory Models", PPoPP 2013.
   CLAUDE.md section 5: deviations from the published algorithm are forbidden
   without justification, so every atomic below names its order and the paper's
   role for it.

   One deque per worker. Only the owner pushes and pops from the bottom; any
   worker may steal from the top.

   The indices are SIGNED, as the algorithm requires: pop on an empty deque
   stores bottom = -1 before deciding it is empty, and a thief that reads that
   -1 as unsigned reads UINT64_MAX, concludes the deque is full of work, and
   steals a slot that was never written. That failure is not hypothetical — it
   is what the M5 producer stress caught. Both sides therefore compare signed
   indices, and the counters wrap as two's complement (a u64 counter narrowed
   to i64), which the algorithm tolerates because all tests take differences.

   Fixed capacity, no growth (ARCHITECTURE section 2): a push on a full deque
   fails and the caller runs the job inline. One slot of the ring is slack
   (`b - t > cap - 2`), which is what lets a thief that read a stale top fall
   back safely. */

#define JOB_DEQUE_MIN_CAP 16

typedef struct JobDeque {
    i64  bottom; /* atomic: owner writes */
    i64  top;    /* atomic: thieves and the owner's arbitration write */
    u32  cap;    /* power of two */
    u32  mask;
    Job* buf;
} JobDeque;

/* The caller supplies the buffer, so a pool makes one allocation for all of its
   deques. cap must be a power of two and at least JOB_DEQUE_MIN_CAP. */
static inline void job_deque_init(JobDeque* q, Job* buf, u32 cap) {
    ASSERT(mem_is_pow2(cap));
    ASSERT(cap >= JOB_DEQUE_MIN_CAP);
    q->bottom = 0;
    q->top = 0;
    q->cap = cap;
    q->mask = cap - 1;
    q->buf = buf;
}

/* Approximate under concurrency: only diagnostics and the idle check read it,
   and a thief racing the owner can make it off by one. */
static inline u32 job_deque_len(const JobDeque* q) {
    const i64 b = __atomic_load_n(&q->bottom, __ATOMIC_RELAXED);
    const i64 t = __atomic_load_n(&q->top, __ATOMIC_RELAXED);
    return b > t ? (u32)(b - t) : 0;
}

/* Owner only. Takes the value, so the caller's job struct is copied under the
   deque's own index discipline. False when the deque is full: the caller owns
   `j` and must run it (Le et al. do not handle growth, and neither do we). */
static inline b32 job_deque_push(JobDeque* q, const Job* j) {
    const i64 b = __atomic_load_n(&q->bottom, __ATOMIC_RELAXED);
    const i64 t = __atomic_load_n(&q->top, __ATOMIC_ACQUIRE);
    if (b - t > (i64)q->cap - 2) return 0;
    q->buf[(u64)b & q->mask] = *j;

    /* Release: publishes the buffer write to a thief that wins the CAS in
       job_deque_steal (its acquire reads this bottom). */
    __atomic_store_n(&q->bottom, b + 1, __ATOMIC_RELEASE);
    return 1;
}

/* Owner only. Pops from the bottom, or steals back the last element when a
   thief is racing for it. The CAS is seq_cst because it arbitrates against the
   thief's seq_cst fence and its own CAS on top; weakening it breaks on ARM and
   costs a plain lock cmpxchg on x86. */
static inline b32 job_deque_pop(JobDeque* q, Job* out) {
    const i64 b = __atomic_load_n(&q->bottom, __ATOMIC_RELAXED) - 1;
    __atomic_store_n(&q->bottom, b, __ATOMIC_RELAXED);
    /* Seq_cst fence: orders the relaxed bottom store against the top load
       below, so a thief cannot observe the lowered bottom without the same
       arbitration result the owner sees (Le et al. section 4). */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const i64 t = __atomic_load_n(&q->top, __ATOMIC_RELAXED);

    if (t <= b) {
        *out = q->buf[(u64)b & q->mask];
        if (t == b) {
            /* One element left and a thief may be taking it: whoever wins the
               CAS owns it, and the loser sees top != b afterwards. */
            i64 expect = t;
            if (!__atomic_compare_exchange_n(&q->top, &expect, t + 1, 0, __ATOMIC_SEQ_CST,
                                             __ATOMIC_RELAXED)) {
                __atomic_store_n(&q->bottom, b + 1, __ATOMIC_RELAXED);
                return 0;
            }
            __atomic_store_n(&q->bottom, b + 1, __ATOMIC_RELAXED);
        }
        return 1;
    }

    /* Empty: restore bottom. A thief that already took the last element left
       top == b + 1, so bottom returns to b + 1, not b. */
    __atomic_store_n(&q->bottom, b + 1, __ATOMIC_RELAXED);
    return 0;
}

/* Any thread but the owner. False when the deque is empty or lost the race. */
static inline b32 job_deque_steal(JobDeque* q, Job* out) {
    const i64 t = __atomic_load_n(&q->top, __ATOMIC_ACQUIRE);
    /* Seq_cst fence: the steal's top and bottom loads must appear in order
       against the owner's bottom store, or a thief reads a fresh top with a
       stale bottom (or the reverse) and corrupts the deque. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const i64 b = __atomic_load_n(&q->bottom, __ATOMIC_ACQUIRE);
    if (t >= b) return 0;

    /* Read before the CAS, as the paper does: a thief that loses the CAS has
       copied a slot nobody will hand it, and its caller discards *out. */
    *out = q->buf[(u64)t & q->mask];
    i64 expect = t;
    if (!__atomic_compare_exchange_n(&q->top, &expect, t + 1, 0, __ATOMIC_SEQ_CST,
                                     __ATOMIC_RELAXED)) {
        return 0; /* another thief won */
    }
    return 1;
}

#endif
