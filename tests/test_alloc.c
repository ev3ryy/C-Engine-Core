#include "tests/test_alloc.h"

#include <stdlib.h>

/* Every allocation is prefixed with a header recording its size, so free and
   realloc can account for bytes without the caller passing the size. */
typedef struct Hdr {
    usize size;
    usize align;
} Hdr;

static void* test_alloc_fn(void* ctx, void* ptr, usize old_size, usize new_size, usize align) {
    TestAllocStats* st = (TestAllocStats*)ctx;
    (void)old_size;

    if (ptr != NULL && new_size == 0) {
        Hdr* h = (Hdr*)ptr - 1;
        st->live_bytes -= h->size;
        --st->live_count;
        ++st->total_frees;
        free(h);
        return NULL;
    }

    if (ptr == NULL) {
        Hdr* h = (Hdr*)malloc(sizeof(Hdr) + new_size + align);
        if (h == NULL) return NULL;
        h->size = new_size;
        h->align = align;
        st->live_bytes += new_size;
        ++st->live_count;
        ++st->total_allocs;
        return (void*)(h + 1);
    }

    Hdr* h = (Hdr*)ptr - 1;
    st->live_bytes -= h->size;
    Hdr* nh = (Hdr*)realloc(h, sizeof(Hdr) + new_size);
    if (nh == NULL) return NULL;
    nh->size = new_size;
    st->live_bytes += new_size;
    return (void*)(nh + 1);
}

void test_alloc_init(Allocator* a, TestAllocStats* stats) {
    stats->live_bytes = 0;
    stats->live_count = 0;
    stats->total_allocs = 0;
    stats->total_frees = 0;
    a->fn = test_alloc_fn;
    a->ctx = stats;
}
