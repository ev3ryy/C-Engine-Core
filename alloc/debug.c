#include "alloc/alloc.h"

#include <stdio.h>

#include "base/assert.h"
#include "base/mem.h"

/* Debug guards, poison and leak reports (ROADMAP M1 step 8). Everything here
   is compiled out in release: a guard costs a store per allocation, which is
   not something a shipping build should pay on a hot path. */

#if !defined(NDEBUG)

#if ASAN_ENABLED
/* ASan's interface is a compiler extension, so it is confined to this file. */
void __asan_poison_memory_region(void const volatile* addr, size_t size);
void __asan_unpoison_memory_region(void const volatile* addr, size_t size);
int  __asan_address_is_poisoned(void const volatile* addr);

void dbg_poison(void* p, usize n) { __asan_poison_memory_region(p, n); }
void dbg_unpoison(void* p, usize n) { __asan_unpoison_memory_region(p, n); }

/* Checking through the shadow avoids reading poisoned memory, which would
   itself be an ASan violation. */
b32 dbg_is_poisoned(const void* p, usize n) {
    const u8* q = (const u8*)p;
    for (usize i = 0; i < n; i += 8) {
        if (!__asan_address_is_poisoned(q + i)) return 0;
    }
    return 1;
}

#else

void dbg_poison(void* p, usize n) { mem_set(p, DBG_POISON_BYTE, n); }
void dbg_unpoison(void* p, usize n) { mem_set(p, 0, n); }

b32 dbg_is_poisoned(const void* p, usize n) {
    const u8* q = (const u8*)p;
    for (usize i = 0; i < n; ++i) {
        if (q[i] != DBG_POISON_BYTE) return 0;
    }
    return 1;
}

#endif

#endif /* !NDEBUG */

#if defined(NDEBUG)
/* Tests still link in release; poisoning itself does not exist there, so the
   helpers become inert rather than absent. */
void dbg_poison(void* p, usize n) { UNUSED(p); UNUSED(n); }
void dbg_unpoison(void* p, usize n) { UNUSED(p); UNUSED(n); }
b32  dbg_is_poisoned(const void* p, usize n) { UNUSED(p); UNUSED(n); return 0; }
#endif

b32 dbg_report(const char* kind, const char* tag, usize live, usize bytes) {
#if !defined(NDEBUG)
    if (live == 0) {
        printf("[alloc] %-6s %-16s clean\n", kind, tag ? tag : "(untagged)");
        return 1;
    }
    printf("[alloc] %-6s %-16s %llu blocks still live, %llu bytes\n", kind,
           tag ? tag : "(untagged)", (unsigned long long)live, (unsigned long long)bytes);
    return 0;
#else
    /* No reporting machinery ships in release; the answer is still exact. */
    UNUSED(kind);
    UNUSED(tag);
    UNUSED(bytes);
    return live == 0;
#endif
}
