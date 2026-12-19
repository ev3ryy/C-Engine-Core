#include "tests/test_alloc.h"

#include <stdint.h>
#include <stdlib.h>

/* Every allocation is a block whose header sits at the start. The payload
   is aligned inside the CRT allocation to the caller's requested alignment;
   the word immediately before the payload holds a back-pointer to the header,
   so free and realloc do not depend on the payload offset. */

typedef struct Hdr {
    usize size;
    usize offset; /* payload - (u8*)this */
} Hdr;

#define HDR_ALIGN _Alignof(max_align_t)

static usize test_alloc_align(usize align) {
    return align > HDR_ALIGN ? align : HDR_ALIGN;
}

static Hdr* test_alloc_header(void* payload) {
    return ((Hdr**)payload)[-1];
}

static u8* test_alloc_payload(usize align, usize new_size) {
    const usize a = test_alloc_align(align);
    const usize need = sizeof(Hdr) + sizeof(Hdr*) + a - 1 + new_size;
    Hdr* raw = (Hdr*)malloc(need);
    if (raw == NULL) return NULL;
    const uintptr_t base = (uintptr_t)raw + sizeof(Hdr) + sizeof(Hdr*);
    const uintptr_t aligned = (base + (a - 1)) & ~(uintptr_t)(a - 1);
    u8* payload = (u8*)aligned;
    raw->size = new_size;
    raw->offset = (usize)(payload - (u8*)raw);
    ((Hdr**)payload)[-1] = raw;
    return payload;
}

static void* test_alloc_fn(void* ctx, void* ptr, usize old_size, usize new_size, usize align) {
    TestAllocStats* st = (TestAllocStats*)ctx;
    (void)old_size;
    if (align == 0) align = 1;

    if (ptr != NULL && new_size == 0) {
        Hdr* h = test_alloc_header(ptr);
        st->live_bytes -= h->size;
        --st->live_count;
        ++st->total_frees;
        free(h);
        return NULL;
    }

    if (ptr == NULL) {
        if (st->fail_at >= 0) {
            if (st->calls >= st->fail_at) {
                ++st->calls;
                return NULL;
            }
            ++st->calls;
        }
        u8* payload = test_alloc_payload(align, new_size);
        if (payload == NULL) return NULL;
        st->live_bytes += new_size;
        ++st->live_count;
        ++st->total_allocs;
        return payload;
    }

    if (st->fail_at >= 0) {
        if (st->calls >= st->fail_at) {
            ++st->calls;
            return NULL;
        }
        ++st->calls;
    }
    Hdr* old = test_alloc_header(ptr);
    u8* dst = test_alloc_payload(align, new_size);
    if (dst == NULL) return NULL;
    const usize copy = old->size < new_size ? old->size : new_size;
    const u8* src = (const u8*)ptr;
    for (usize i = 0; i < copy; ++i) dst[i] = src[i];
    st->live_bytes -= old->size;
    free(old);
    st->live_bytes += new_size;
    return dst;
}

void test_alloc_init(Allocator* a, TestAllocStats* stats) {
    stats->live_bytes = 0;
    stats->live_count = 0;
    stats->total_allocs = 0;
    stats->total_frees = 0;
    stats->fail_at = -1;
    stats->calls = 0;
    a->fn = test_alloc_fn;
    a->ctx = stats;
}
