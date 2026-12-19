#include "alloc/alloc.h"

#include "base/assert.h"
#include "base/mem.h"

/* Arena: reserve once, bump-allocate, commit granules on demand.
   A request commits up to the granule containing its last byte, never more, so
   sequential small allocations fault in one chunk at a time. reset rewinds and
   decommits the idle tail beyond ARENA_KEEP_GRANULES, which keeps a frame that
   briefly deepens from repeating the faults on the next frame. */

b32 arena_init(Arena* a, usize reserve) {
    a->offset = 0;
    a->committed = 0;
    return vm_reserve(&a->vm, reserve ? reserve : VM_GRANULE);
}

void arena_destroy(Arena* a) {
    if (a->vm.base != NULL) vm_release(&a->vm);
    a->offset = 0;
    a->committed = 0;
}

void* arena_alloc(Arena* a, usize size, usize align) {
    ASSERT(size != 0);
    ASSERT(mem_is_pow2(align));
    /* The base is only guaranteed VM_GRANULE-aligned; larger alignments
       cannot be honoured by offsetting inside the reservation. */
    if (align > VM_GRANULE) return NULL;
    const usize start = mem_align_up(a->offset, align);
    if (start > a->vm.reserve || size > a->vm.reserve - start) return NULL;
    const usize end = start + size;

    const usize need = mem_align_up(end, VM_GRANULE);
    if (need > a->committed) {
        if (!vm_commit(&a->vm, a->committed, need - a->committed)) return NULL;
        a->committed = need;
    }

    a->offset = end;
#if !defined(NDEBUG)
    /* reset poisoned everything past its mark; a reused range must come back
       before the caller writes to it. */
    dbg_unpoison((u8*)a->vm.base + start, size);
#endif
    return (u8*)a->vm.base + start;
}

usize arena_mark(const Arena* a) { return a->offset; }

void arena_reset(Arena* a, usize mark) {
    ASSERT(mark <= a->offset);
    a->offset = mark;
    const usize keep = mem_align_up(mark, VM_GRANULE) + ARENA_KEEP_GRANULES * VM_GRANULE;
    if (a->committed > keep) {
        /* A failed decommit is not fatal: the pages simply stay committed and
           the accounting follows reality. */
        if (vm_decommit(&a->vm, keep, a->committed - keep)) a->committed = keep;
    }
#if !defined(NDEBUG)
    if (mark < a->committed) dbg_poison((u8*)a->vm.base + mark, a->committed - mark);
#endif
}

usize arena_committed(const Arena* a) { return a->committed; }
usize arena_used(const Arena* a) { return a->offset; }
