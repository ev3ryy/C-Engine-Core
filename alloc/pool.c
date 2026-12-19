#include "alloc/alloc.h"

#include "base/assert.h"
#include "base/mem.h"

/* Fixed-size blocks out of one reservation. The free list lives in the block
   headers, so an exhausted pool costs no allocation and free is O(1).

   A block is one stride: [header + alignment pad][payload]. The payload is
   placed so its last byte is the last byte of the block's committed span,
   which makes "one past the payload" the first unwritable byte — the bounds
   test every backends share. In guard mode the stride carries one extra,
   uncommitted granule after the payload, so a write past the payload faults
   immediately instead of silently landing in the next block. */

typedef struct PoolHdr {
    usize next_free; /* 1-based index of the next free block; 0 ends the list */
} PoolHdr;

b32 pool_init(Pool* p, usize block_size, usize align, usize count, b32 guard) {
    ASSERT(block_size != 0);
    ASSERT(count != 0);
    /* Any granule power of two: base and stride are granule-aligned, so the
       payload (block_size - payload_off from the committed end) stays aligned
       as long as block_size is a multiple of align. */
    ASSERT(mem_is_pow2(align) && align <= VM_GRANULE);
    ASSERT(block_size % align == 0); /* keeps the payload aligned in every block */

    const usize hdr = mem_align_up(sizeof(PoolHdr), align);
    if (block_size > (usize)-1 - hdr) return 0;
    const usize span = hdr + block_size;
    if (span > (usize)-1 - (VM_GRANULE - 1)) return 0;
    const usize aligned = mem_align_up(span, VM_GRANULE);
    if (guard && aligned > (usize)-1 - VM_GRANULE) return 0;
    const usize stride = aligned + (guard ? VM_GRANULE : 0);
    const usize committed = stride - (guard ? VM_GRANULE : 0);
    if (count > (usize)-1 / stride) return 0;
    const usize total = stride * count;

    p->block_size = block_size;
    p->payload_off = committed - block_size;
    p->stride = stride;
    p->count = count;
    p->avail = count;
    p->guard = guard;

    if (!vm_reserve(&p->vm, total)) return 0;

    /* Commit each block's span (header + payload) but never the fence granule
       that follows it, so the fault fences stay uncommitted even though the
       free-list headers must be writable right away. */
    p->free_head = count ? 1 : 0;
    for (usize i = 0; i < count; ++i) {
        if (!vm_commit(&p->vm, i * stride, committed)) {
            vm_release(&p->vm);
            return 0;
        }
#if !defined(NDEBUG)
        /* A fresh reservation can reuse an address a previous pool poisoned;
           ASan's shadow survives the VM cycle, so clear it before writing. */
        dbg_unpoison((u8*)p->vm.base + i * stride, committed);
#endif
        PoolHdr* h = (PoolHdr*)((u8*)p->vm.base + i * stride);
        h->next_free = (i + 1 < count) ? i + 2 : 0;
    }
    return 1;
}

void pool_destroy(Pool* p) {
    if (p->vm.base != NULL) vm_release(&p->vm);
    p->avail = 0;
    p->free_head = 0;
}

void* pool_alloc(Pool* p) {
    if (p->free_head == 0) return NULL;
    const usize idx = p->free_head - 1;
    u8* blk = (u8*)p->vm.base + idx * p->stride;
    p->free_head = ((PoolHdr*)blk)->next_free;
    --p->avail;
    u8* payload = blk + p->payload_off;
#if !defined(NDEBUG)
    dbg_unpoison(payload, p->block_size);
#endif
    return payload;
}

void pool_free(Pool* p, void* block) {
    if (block == NULL) return;
    u8* payload = (u8*)block;
    /* Validate through integers before forming any pointer into the pool. */
    const usize payload_addr = (usize)payload;
    const usize base_addr = (usize)p->vm.base;
    VERIFY(payload_addr >= base_addr + p->payload_off);
    const usize off = payload_addr - base_addr - p->payload_off;
    VERIFY(off % p->stride == 0 && off / p->stride < p->count);
    u8* blk = (u8*)p->vm.base + off;
    PoolHdr* h = (PoolHdr*)blk;
    h->next_free = p->free_head;
    p->free_head = off / p->stride + 1;
    ++p->avail;
#if !defined(NDEBUG)
    dbg_poison(payload, p->block_size);
#endif
}

usize pool_avail(const Pool* p) { return p->avail; }
usize pool_block_size(const Pool* p) { return p->block_size; }
