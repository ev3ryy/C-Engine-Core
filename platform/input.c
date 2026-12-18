#include "base/assert.h"
#include "base/compiler.h"
#include "base/mem.h"
#include "platform/platform.h"

/* The input ring (ROADMAP M7): single producer, single consumer, no locks.
   The producer is the window/pump thread; the consumer is the engine thread's
   input phase. It is portable because both pieces of the pair are: only the
   window that feeds it is OS-specific.

   Full is a refusal plus a counter, exactly as the profiler and event rings
   behave: an input sample lost to a full ring is recoverable (the next sample
   arrives in a millisecond), while blocking the pump thread could stall the
   window during a drag. Index arithmetic wraps as u32 on purpose; every check
   takes a difference. */

#define INPUT_RING_CAP 1024
#define INPUT_RING_MASK (INPUT_RING_CAP - 1)

typedef struct InputRing {
    InputEvent buf[INPUT_RING_CAP];
    /* Producer and consumer words never share a cache line (CLAUDE.md section
       5, false sharing). */
    _Alignas(CACHE_LINE) u32 write; /* atomic: producer only */
    _Alignas(CACHE_LINE) u32 read;  /* atomic: consumer only */
    /* Counters are touched by both sides in stats, so they are atomic adds. */
    _Alignas(CACHE_LINE) u64 pushed;
    u64 dropped;
    u32 pad;
} InputRing;

STATIC_ASSERT((INPUT_RING_CAP & (INPUT_RING_CAP - 1)) == 0, "the ring mask assumes a power of two");
STATIC_ASSERT(sizeof(InputRing) % CACHE_LINE == 0, "InputRing stays cache-line sized");

static InputRing g_input;

b32 platform_input_push(const InputEvent* e) {
    ASSERT(e != NULL);
    InputRing* r = &g_input;
    const u32 w = __atomic_load_n(&r->write, __ATOMIC_RELAXED);
    const u32 rd = __atomic_load_n(&r->read, __ATOMIC_ACQUIRE);
    if ((u32)(w - rd) == INPUT_RING_CAP) {
        __atomic_fetch_add(&r->dropped, 1, __ATOMIC_RELAXED);
        return 0;
    }
    r->buf[w & INPUT_RING_MASK] = *e;
    /* Release: the slot write above happens before the consumer's acquire load
       of `write` sees this index. */
    __atomic_store_n(&r->write, w + 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&r->pushed, 1, __ATOMIC_RELAXED);
    return 1;
}

b32 platform_input_poll(InputEvent* out) {
    ASSERT(out != NULL);
    InputRing* r = &g_input;
    const u32 rd = __atomic_load_n(&r->read, __ATOMIC_RELAXED);
    const u32 w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
    if (rd == w) return 0;
    *out = r->buf[rd & INPUT_RING_MASK];
    /* Release: the slot is free to be overwritten only after the copy above
       completed, which is what the producer's acquire load relies on. */
    __atomic_store_n(&r->read, rd + 1, __ATOMIC_RELEASE);
    return 1;
}

void platform_input_stats(InputStats* out) {
    ASSERT(out != NULL);
    out->pushed = __atomic_load_n(&g_input.pushed, __ATOMIC_RELAXED);
    out->dropped = __atomic_load_n(&g_input.dropped, __ATOMIC_RELAXED);
    const u32 w = __atomic_load_n(&g_input.write, __ATOMIC_ACQUIRE);
    const u32 rd = __atomic_load_n(&g_input.read, __ATOMIC_ACQUIRE);
    out->queued = (u32)(w - rd);
}

void platform_input_reset_dbg(void) {
    mem_zero(&g_input, sizeof g_input);
}
