#include "tests/test_alloc.h"

#include <stdlib.h>

/* Every allocation is a block whose header sits at the start. The payload
   starts at an offset that satisfies the caller's alignment, and the word
   immediately before the payload holds a back-pointer to the header, so free
   and realloc find the block without the caller passing a size and without
   assuming ptr - 1 is the header (it is not when the payload is cache-line
   aligned, which M5's job pool asks for).

   Alignment: max(requested, _Alignof(max_align_t)), enough for a pool of
   cache-line structures to keep its static asserts honest. */

typedef struct Hdr {
    usize size;
    usize offset; /* payload - (u8*)this */
} Hdr;

#define HDR_ALIGN _Alignof(max_align_t)

/* The payload is placed so that both the offset and the back-pointer before it
   are naturally aligned. */
static usize test_alloc_offset(usize align) {
    const usize a = align > HDR_ALIGN ? align : HDR_ALIGN;
    return (sizeof(Hdr) + sizeof(Hdr*) + a - 1) & ~(a - 1);
}

static Hdr* test_alloc_header(void* payload) {
    return ((Hdr**)payload)[-1];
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
        const usize off = test_alloc_offset(align);
        Hdr* h = (Hdr*)malloc(off + new_size);
        if (h == NULL) return NULL;
        h->size = new_size;
        h->offset = off;
        u8* payload = (u8*)h + off;
        ((Hdr**)payload)[-1] = h;
        st->live_bytes += new_size;
        ++st->live_count;
        ++st->total_allocs;
        return payload;
    }

    Hdr* h = test_alloc_header(ptr);
    const usize off = test_alloc_offset(align);
    Hdr* nh = (Hdr*)malloc(off + new_size);
    if (nh == NULL) return NULL;
    const usize copy = h->size < new_size ? h->size : new_size;
    u8* dst = (u8*)nh + off;
    const u8* src = (const u8*)ptr;
    for (usize i = 0; i < copy; ++i) dst[i] = src[i];
    st->live_bytes -= h->size;
    free(h);
    nh->size = new_size;
    nh->offset = off;
    ((Hdr**)dst)[-1] = nh;
    st->live_bytes += new_size;
    return dst;
}

void test_alloc_init(Allocator* a, TestAllocStats* stats) {
    stats->live_bytes = 0;
    stats->live_count = 0;
    stats->total_allocs = 0;
    stats->total_frees = 0;
    a->fn = test_alloc_fn;
    a->ctx = stats;
}
