#include "alloc/alloc.h"

#include "base/assert.h"
#include "base/mem.h"

/* The vm-backed Allocator: one reservation per request. This is the backing
   for the TLSF heap and nothing on a hot path should use it directly — an
   arena is what bump allocation wants, and the heap is what long-lived data
   wants. */

typedef struct VmHdr {
    VmRegion region;
    usize    payload; /* offset of the aligned payload inside the region */
    usize    size;
    usize    align;
} VmHdr;

static usize vm_hdr_payload(usize align) {
    return mem_align_up(sizeof(VmHdr), align);
}

static b32 vm_align_is_ok(usize align) {
    return mem_is_pow2(align) && align >= 1 && align <= VM_GRANULE;
}

static void* alloc_vm_fn(void* ctx, void* ptr, usize old_size, usize new_size, usize align) {
    AllocVmStats* st = (AllocVmStats*)ctx;

    /* Alignment applies to the returned pointer, so the header is padded out
       to it and the payload starts on an aligned address. */
    if (!vm_align_is_ok(align)) PANIC("alloc_vm: alignment must be a power of two up to VM_GRANULE");

    if (ptr == NULL && new_size == 0) return NULL;

    if (ptr != NULL && new_size == 0) {
        /* The header sits inside the region, so take the copy out before
           releasing it: vm_release writes the cleared fields back. */
        VmRegion region = ((VmHdr*)ptr - 1)->region;
        st->reserved -= region.reserve;
        st->committed -= region.reserve;
        ++st->frees;
        vm_release(&region);
        return NULL;
    }

    if (ptr != NULL) {
        /* Copy, allocate the new size, release the old one. A realloc that
           reserves in place would have to grow inside a fixed reservation. */
        const usize copy = old_size < new_size ? old_size : new_size;
        void* np = alloc_vm_fn(ctx, NULL, 0, new_size, align);
        if (np == NULL) return NULL;
        mem_copy(np, ptr, copy);
        alloc_vm_fn(ctx, ptr, old_size, 0, align);
        return np;
    }

    VmRegion region;
    const usize payload = vm_hdr_payload(align);
    if (new_size > (usize)-1 - payload) return NULL;
    if (!vm_reserve(&region, payload + new_size)) return NULL;
    if (!vm_commit(&region, 0, payload + new_size)) {
        vm_release(&region);
        return NULL;
    }
    /* The header sits immediately before the payload, so free and realloc
       reach it as ptr - 1 without knowing the region base. */
    VmHdr* h = (VmHdr*)((u8*)region.base + payload - sizeof(VmHdr));
    h->region = region;
    h->payload = payload;
    h->size = new_size;
    h->align = align;
    st->reserved += region.reserve;
    st->committed += region.reserve;
    if (st->committed > st->peak_committed) st->peak_committed = st->committed;
    ++st->allocs;
    return (u8*)region.base + payload;
}

Allocator alloc_vm_create(AllocVmStats* stats) {
    ASSERT(stats != NULL);
    mem_zero(stats, sizeof *stats);
    Allocator a;
    a.fn = alloc_vm_fn;
    a.ctx = stats;
    return a;
}

void alloc_vm_tag(Allocator* a, const char* tag) {
    ASSERT(a->ctx != NULL);
    ((AllocVmStats*)a->ctx)->tag = tag;
}

b32 alloc_vm_report(Allocator* a) {
    const AllocVmStats* st = (AllocVmStats*)a->ctx;
    const usize free_count = st->allocs - st->frees;
    return dbg_report("vm", st->tag, free_count, st->committed);
}
