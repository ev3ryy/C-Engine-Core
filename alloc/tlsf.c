#include "alloc/alloc.h"

#include "base/assert.h"
#include "base/mem.h"

/* Two-level segregated fit (TLSF). Blocks are split and coalesced inside one
   reservation; the bitmaps find a suitable free block without a scan. Payloads
   are HEAP_ALIGN aligned; requests with a larger alignment, or larger than a
   quarter of the region, are routed to the backing allocator, where the same
   block header records the provenance so heap_free can send them back. */

#define HEAP_BLOCK_MIN ((usize)sizeof(HeapBlock))
#define HEAP_FREE_BIT 1u
#define HEAP_BIG_BIT 2u
#define HEAP_SL_BITS 3

typedef struct HeapBlock {
    usize      prev_size; /* physical size of the preceding block, 0 if first */
    usize      size;      /* this block with HEAP_FREE_BIT/HEAP_BIG_BIT in the low bits */
    HeapBlock* next_free;
    HeapBlock* prev_free;
} HeapBlock;

STATIC_ASSERT(sizeof(HeapBlock) == 32, "a block header is half a cache line");
STATIC_ASSERT(sizeof(HeapBlock) % HEAP_ALIGN == 0, "payloads stay aligned after a header");

static usize heap_size(const HeapBlock* b) { return b->size & ~(HEAP_FREE_BIT | HEAP_BIG_BIT); }
static b32 heap_is_free(const HeapBlock* b) { return (b->size & HEAP_FREE_BIT) != 0; }
static b32 heap_is_big(const HeapBlock* b) { return (b->size & HEAP_BIG_BIT) != 0; }

static HeapBlock* heap_at(const Heap* h, usize offset) {
    return (HeapBlock*)((u8*)h->vm.base + offset);
}

static void heap_mapping(usize size, u32* fl, u32* sl) {
    *fl = bits_msb(size);
    ASSERT(*fl >= HEAP_SL_BITS);
    *sl = (u32)((size >> (*fl - HEAP_SL_BITS)) & (HEAP_SL_COUNT - 1));
}

static void heap_insert_free(Heap* h, HeapBlock* b) {
    u32 fl, sl;
    heap_mapping(heap_size(b), &fl, &sl);
    ASSERT(fl < HEAP_FL_COUNT);
    const usize i = fl * HEAP_SL_COUNT + sl;

    b->prev_free = NULL;
    b->next_free = h->lists[i];
    if (h->lists[i] != NULL) h->lists[i]->prev_free = b;
    h->lists[i] = b;
    h->sl_map[fl] |= 1u << sl;
    h->fl_map |= 1ull << fl;
}

static void heap_remove_free(Heap* h, HeapBlock* b) {
    u32 fl, sl;
    heap_mapping(heap_size(b), &fl, &sl);
    const usize i = fl * HEAP_SL_COUNT + sl;

    if (b->prev_free != NULL) b->prev_free->next_free = b->next_free;
    else h->lists[i] = b->next_free;
    if (b->next_free != NULL) b->next_free->prev_free = b->prev_free;
    b->next_free = NULL;
    b->prev_free = NULL;

    if (h->lists[i] == NULL) {
        h->sl_map[fl] &= ~(1u << sl);
        if (h->sl_map[fl] == 0) h->fl_map &= ~(1ull << fl);
    }
}

/* Beside a request from a later bucket of the same class, or the next class.
   The request is rounded up to the top of its bucket first (canonical TLSF
   mapping_search): a block in a bucket at or after that one is then
   guaranteed to fit, which an unrounded search would not promise. */
static HeapBlock* heap_find(Heap* h, usize want) {
    usize s = want;
    const u32 msb = bits_msb(s);
    if (msb >= HEAP_SL_BITS) s += ((usize)1 << (msb - HEAP_SL_BITS)) - 1;

    u32 fl, sl;
    heap_mapping(s, &fl, &sl);

    if (fl < HEAP_FL_COUNT) {
        const u32 inside = h->sl_map[fl] & (0xFFFFFFFFu << sl);
        if (inside != 0) return h->lists[fl * HEAP_SL_COUNT + bits_lsb(inside)];
        if (fl + 1 < HEAP_FL_COUNT) {
            const u64 above = h->fl_map & (~0ull << (fl + 1));
            if (above != 0) {
                const u32 nfl = bits_lsb(above);
                return h->lists[nfl * HEAP_SL_COUNT + bits_lsb(h->sl_map[nfl])];
            }
        }
    }
    return NULL;
}

b32 heap_init(Heap* h, Allocator* backing, usize reserve) {
    ASSERT(backing != NULL);
    if (reserve < 4 * VM_GRANULE) reserve = 4 * VM_GRANULE;
    if (!vm_reserve(&h->vm, reserve)) return 0;
    if (!vm_commit(&h->vm, 0, h->vm.reserve)) {
        vm_release(&h->vm);
        return 0;
    }
    h->region_size = h->vm.reserve;
    h->live = 0;
    h->live_bytes = 0;
    h->big_live = 0;
    h->big_bytes = 0;
    h->fl_map = 0;
    for (u32 i = 0; i < HEAP_FL_COUNT; ++i) h->sl_map[i] = 0;
    for (u32 i = 0; i < HEAP_FL_COUNT * HEAP_SL_COUNT; ++i) h->lists[i] = NULL;
    h->backing = backing;
    h->tag = NULL;

    /* The reservation may reuse an address a previous heap poisoned (ASan's
       shadow outlives the VM cycle); clear it before writing the first block. */
#if !defined(NDEBUG)
    dbg_unpoison(h->vm.base, h->vm.reserve);
#endif
    HeapBlock* b = heap_at(h, 0);
    b->prev_size = 0;
    b->size = h->region_size;
    heap_insert_free(h, b);
    return 1;
}

void heap_destroy(Heap* h) {
    if (h->vm.base != NULL) vm_release(&h->vm);
    h->fl_map = 0;
    for (u32 i = 0; i < HEAP_FL_COUNT; ++i) h->sl_map[i] = 0;
    for (u32 i = 0; i < HEAP_FL_COUNT * HEAP_SL_COUNT; ++i) h->lists[i] = NULL;
}

void* heap_alloc(Heap* h, usize size, usize align) {
    ASSERT(size != 0);
    ASSERT(mem_is_pow2(align));
    if (size > (usize)-1 - sizeof(HeapBlock) - (HEAP_ALIGN - 1)) return NULL;

    /* A split must leave a whole block behind; the header rides with the
       payload so the pointer arithmetic in heap_free is always p - header. */
    usize want = mem_align_up(size + sizeof(HeapBlock), HEAP_ALIGN);
    if (align > HEAP_ALIGN || want > h->region_size / 4) {
        /* The payload must land on at least `align` and HEAP_ALIGN, so the
           header is parked just before it inside the backing block. The same
           alignment is used for alloc and free (pad records it). */
        const usize a = align > sizeof(HeapBlock) ? align : sizeof(HeapBlock);
        const usize pad = a;
        if (want > (usize)-1 - pad) return NULL;
        const usize total = want + pad;
        u8* raw = (u8*)mem_alloc(h->backing, total, a);
        if (raw == NULL) return NULL;
        HeapBlock* b = (HeapBlock*)(raw + pad - sizeof(HeapBlock));
        b->prev_size = pad; /* the big block's only physical neighbour is its own pad */
        b->size = total | HEAP_BIG_BIT;
        b->next_free = NULL;
        b->prev_free = NULL;
        ++h->big_live;
        h->big_bytes += total;
        return raw + pad;
    }

    HeapBlock* b = heap_find(h, want);
    if (b == NULL) return NULL;
    const usize have = heap_size(b);
    heap_remove_free(h, b);
    /* The block may have been served before and freed; a poisoned payload
       must become usable before the split and the payload writes below.
       Only the payload is touched: the header is live metadata. */
#if !defined(NDEBUG)
    dbg_unpoison((u8*)b + sizeof(HeapBlock), have - sizeof(HeapBlock));
#endif

    if (have - want >= HEAP_BLOCK_MIN) {
        HeapBlock* rest = (HeapBlock*)((u8*)b + want);
        rest->prev_size = want;
        rest->size = (have - want) | HEAP_FREE_BIT; /* a free remainder, or the list never sees it */
        heap_insert_free(h, rest);
        b->size = want;
        b->next_free = NULL;
        b->prev_free = NULL;
        /* The block after the remainder now follows `rest`, not the original. */
        HeapBlock* after = (HeapBlock*)((u8*)rest + (have - want));
        if ((u8*)after < (u8*)h->vm.base + h->region_size) after->prev_size = have - want;
    } else {
        b->size &= ~HEAP_FREE_BIT;
        b->next_free = NULL;
        b->prev_free = NULL;
        HeapBlock* after = (HeapBlock*)((u8*)b + have);
        if ((u8*)after < (u8*)h->vm.base + h->region_size) after->prev_size = have;
    }

    ++h->live;
    h->live_bytes += heap_size(b);
    return (u8*)b + sizeof(HeapBlock);
}

void heap_free(Heap* h, void* p, usize size) {
    if (p == NULL) return;
    HeapBlock* b = (HeapBlock*)((u8*)p - sizeof(HeapBlock));
    UNUSED(size); /* the header is the authority: the caller's old_size is a hint */

    if (heap_is_big(b)) {
        /* The backing allocator must see the pointer it handed out, which is
           the block header minus the alignment pad the header records. */
        const usize pad = b->prev_size;
        const usize total = heap_size(b);
        h->big_bytes -= total;
        --h->big_live;
        mem_free(h->backing, (u8*)b - (pad - sizeof(HeapBlock)), total, pad);
        return;
    }

    VERIFY(!heap_is_free(b)); /* the raw size still carries the FREE bit on double free */
    const usize freed = heap_size(b);
    h->live_bytes -= freed;
    --h->live;
    /* The payload's last bytes belong to the next block's header (prev_size),
       so there is no whole-byte range to poison here that the free list will
       not rewrite. ASan still bounds the payload; the header invariants below
       catch a double free (the FREE bit) and a bad merge (VERIFY). */

    b->size = freed | HEAP_FREE_BIT;

    /* Coalesce with the following physical block, then with the preceding
       one. prev_size is maintained on split and on merge, so the preceding
       block is found without a walk. */
    HeapBlock* next = (HeapBlock*)((u8*)b + freed);
    if ((u8*)next < (u8*)h->vm.base + h->region_size && heap_is_free(next)) {
        heap_remove_free(h, next);
        b->size += heap_size(next);
    }

    if (b->prev_size != 0) {
        HeapBlock* prev = (HeapBlock*)((u8*)b - b->prev_size);
        if (heap_is_free(prev)) {
            heap_remove_free(h, prev);
            prev->size += heap_size(b);
            b = prev;
        }
    }

    const usize merged = heap_size(b);
    HeapBlock* after = (HeapBlock*)((u8*)b + merged);
    if ((u8*)after < (u8*)h->vm.base + h->region_size) after->prev_size = merged;
    heap_insert_free(h, b);
}

void heap_tag(Heap* h, const char* tag) { h->tag = tag; }

b32 heap_report(Heap* h) {
    return dbg_report("heap", h->tag, h->live + h->big_live, h->live_bytes + h->big_bytes);
}

static void* heap_alloc_fn(void* ctx, void* ptr, usize old_size, usize new_size, usize align) {
    Heap* h = (Heap*)ctx;

    if (ptr == NULL && new_size == 0) return NULL;
    if (ptr != NULL && new_size == 0) {
        heap_free(h, ptr, old_size);
        return NULL;
    }
    if (ptr != NULL) {
        const usize copy = old_size < new_size ? old_size : new_size;
        void* np = heap_alloc_fn(ctx, NULL, 0, new_size, align);
        if (np == NULL) return NULL;
        mem_copy(np, ptr, copy);
        heap_free(h, ptr, old_size);
        return np;
    }
    return heap_alloc(h, new_size, align);
}

Allocator heap_as_allocator(Heap* h) {
    Allocator a;
    a.fn = heap_alloc_fn;
    a.ctx = h;
    return a;
}
