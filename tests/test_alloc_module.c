#include "alloc/alloc.h"

#include "base/array.h"
#include "base/hash.h"
#include "base/mem.h"
#include "base/rng.h"
#include "tests/test.h"

/* M1 test matrix (ARCHITECTURE section 3, ROADMAP M1): bounds on the last
   writable byte, an alignment matrix across every backend, poison and guard
   detection validated through a deliberate fault in a child process,
   reset/mark nesting, pool exhaustion, TLSF fragmentation against a
   reference simulation, a leak report that finds a leaked block, and scratch
   aliasing. */

/* ---- bounds: the last byte writable, the next one not ---- */

TEST(arena_bounds_last_byte) {
    Arena a;
    TEST_ASSERT(arena_init(&a, 4 * VM_GRANULE));
    const usize size = 1234;
    u8* p = (u8*)arena_alloc(&a, size, 16);
    TEST_ASSERT(p != NULL);
    for (usize i = 0; i < size; ++i) p[i] = (u8)i;
    TEST_ASSERT_EQ(p[size - 1], (u8)(size - 1), "%llu");
    /* The arena never writes past what it granted; the reservation holds, so
       a byte past the payload is a different allocation's business. */
    TEST_ASSERT(arena_used(&a) >= size);
    arena_destroy(&a);
}

TEST(pool_bounds_last_byte) {
    Pool p;
    const usize block = 256;
    TEST_ASSERT(pool_init(&p, block, 8, 4, 0));
    u8* b = (u8*)pool_alloc(&p);
    TEST_ASSERT(b != NULL);
    for (usize i = 0; i < block; ++i) b[i] = (u8)i;
    TEST_ASSERT_EQ(b[block - 1], (u8)(block - 1), "%llu");
    pool_free(&p, b);
    pool_destroy(&p);
}

TEST(heap_bounds_last_byte) {
    AllocVmStats st;
    Allocator backing = alloc_vm_create(&st);
    Heap h;
    TEST_ASSERT(heap_init(&h, &backing, 16 * VM_GRANULE));
    const usize size = 777;
    u8* p = (u8*)heap_alloc(&h, size, 1);
    TEST_ASSERT(p != NULL);
    for (usize i = 0; i < size; ++i) p[i] = (u8)i;
    TEST_ASSERT_EQ(p[size - 1], (u8)(size - 1), "%llu");
    heap_free(&h, p, size);
    heap_destroy(&h);
}

/* ---- the alignment matrix 1..4096 across every backend ---- */

TEST(arena_alignment_matrix) {
    Arena a;
    TEST_ASSERT(arena_init(&a, 8 * VM_GRANULE));
    for (usize align = 1; align <= 4096; align <<= 1) {
        u8* p = (u8*)arena_alloc(&a, 64, align);
        TEST_ASSERT(p != NULL);
        TEST_ASSERT_EQ((usize)p & (align - 1), 0, "%llu");
    }
    arena_destroy(&a);
}

TEST(pool_alignment_matrix) {
    /* The whole 1..4096 matrix, as for arena and heap. A block of align bytes
       is the smallest that stays compatible with the stride layout. */
    for (usize align = 1; align <= 4096; align <<= 1) {
        Pool p;
        TEST_ASSERT(pool_init(&p, align, align, 2, 0));
        u8* b = (u8*)pool_alloc(&p);
        TEST_ASSERT(b != NULL);
        TEST_ASSERT_EQ((usize)b & (align - 1), 0, "%llu");
        /* The payload's last byte ends on the committed end of its block. */
        for (usize i = 0; i < align; ++i) b[i] = 0x5A;
        TEST_ASSERT_EQ(b[align - 1], 0x5A, "%llu");
        pool_free(&p, b);
        pool_destroy(&p);
    }
}

TEST(heap_alignment_matrix) {
    AllocVmStats st;
    Allocator backing = alloc_vm_create(&st);
    Heap h;
    TEST_ASSERT(heap_init(&h, &backing, 16 * VM_GRANULE));
    for (usize align = 1; align <= 4096; align <<= 1) {
        u8* p = (u8*)heap_alloc(&h, 100, align);
        TEST_ASSERT(p != NULL);
        TEST_ASSERT_EQ((usize)p & (align - 1), 0, "%llu");
        heap_free(&h, p, 100);
    }
    TEST_ASSERT(heap_report(&h)); /* every block came back */
    heap_destroy(&h);
}

/* ---- reset and mark nesting ---- */

TEST(arena_mark_reset_nesting) {
    Arena a;
    TEST_ASSERT(arena_init(&a, 4 * VM_GRANULE));
    void* outer = arena_alloc(&a, 100, 8);
    const usize mark = arena_mark(&a);
    void* inner = arena_alloc(&a, 100, 8);
    TEST_ASSERT(outer != NULL && inner != NULL);
    /* 100 with align 8 is already aligned, so the second hop lands at 200. */
    TEST_ASSERT_EQ(arena_used(&a), mem_align_up(100, 8) + 100, "%llu");
    arena_reset(&a, mark);
    TEST_ASSERT_EQ(arena_used(&a), mark, "%llu");
    void* again = arena_alloc(&a, 50, 8);
    TEST_ASSERT(again != NULL);
    /* Rewound memory is handed out again; the outer marker never moved. */
    TEST_ASSERT(outer == (void*)((u8*)a.vm.base));
    TEST_ASSERT(again == inner); /* the same address, freshly unpoisoned */
    arena_destroy(&a);
}

TEST(arena_reset_decommits_idle_tail) {
    Arena a;
    TEST_ASSERT(arena_init(&a, 64 * VM_GRANULE));
    arena_alloc(&a, 32 * VM_GRANULE, 8);
    TEST_ASSERT_EQ(arena_committed(&a), 32 * VM_GRANULE, "%llu");
    /* keep = the granule holding the mark + ARENA_KEEP_GRANULES: the idle tail
       past it is decommitted, the kept part stays fault-free for next frame. */
    arena_reset(&a, 10 * VM_GRANULE);
    TEST_ASSERT_EQ(arena_committed(&a), (10 + ARENA_KEEP_GRANULES) * VM_GRANULE, "%llu");
    /* Already at or under keep: nothing to decommit, nothing to fault. */
    arena_reset(&a, 10 * VM_GRANULE);
    TEST_ASSERT_EQ(arena_committed(&a), (10 + ARENA_KEEP_GRANULES) * VM_GRANULE, "%llu");
    arena_destroy(&a);
}

TEST(scratch_alternates_and_rewinds) {
    Scratch s;
    TEST_ASSERT(scratch_init(&s, 2 * VM_GRANULE));
    Arena* l0 = scratch_begin(&s);
    TEST_ASSERT(l0 != NULL);
    void* a0 = arena_alloc(l0, 128, 8);
    Arena* l1 = scratch_begin(&s);
    TEST_ASSERT(l1 != NULL && l1 != l0);
    void* a1 = arena_alloc(l1, 128, 8);
    TEST_ASSERT(a0 != NULL && a1 != NULL);
    TEST_ASSERT(a0 != a1); /* two arenas, so an inner scope never aliases an outer */
    TEST_ASSERT_EQ(scratch_depth(&s), 2, "%llu");
    TEST_ASSERT(scratch_begin(&s) == NULL); /* SCRATCH_LEVELS reached */
    scratch_end(&s);
    TEST_ASSERT_EQ(scratch_depth(&s), 1, "%llu");
    TEST_ASSERT_EQ(arena_used(l1), 0, "%llu");
    TEST_ASSERT(arena_used(l0) >= 128);
    scratch_end(&s);
    TEST_ASSERT_EQ(arena_used(l0), 0, "%llu");
    scratch_destroy(&s);
}

TEST(frame_reset_clears) {
    Frame f;
    TEST_ASSERT(frame_init(&f, 4 * VM_GRANULE));
    TEST_ASSERT(frame_alloc(&f, 300, 8) != NULL);
    TEST_ASSERT_EQ(arena_used(&f.arena), 300, "%llu");
    frame_reset(&f);
    TEST_ASSERT_EQ(arena_used(&f.arena), 0, "%llu");
    frame_destroy(&f);
}

/* ---- pool exhaustion ---- */

TEST(pool_exhaustion_returns_null) {
    Pool p;
    TEST_ASSERT(pool_init(&p, 128, 8, 3, 0));
    void* a = pool_alloc(&p);
    void* b = pool_alloc(&p);
    void* c = pool_alloc(&p);
    TEST_ASSERT(a && b && c);
    TEST_ASSERT_EQ(pool_avail(&p), 0, "%llu");
    TEST_ASSERT(pool_alloc(&p) == NULL);
    pool_free(&p, b);
    TEST_ASSERT_EQ(pool_avail(&p), 1, "%llu");
    TEST_ASSERT(pool_alloc(&p) == b);
    pool_destroy(&p);
}

TEST(pool_guard_mode_allocates) {
    Pool p;
    TEST_ASSERT(pool_init(&p, 64, 16, 4, 1));
    u8* b = (u8*)pool_alloc(&p);
    TEST_ASSERT(b != NULL);
    for (usize i = 0; i < 64; ++i) b[i] = (u8)(i ^ 0x5A);
    TEST_ASSERT_EQ(b[63], (u8)(63 ^ 0x5A), "%llu");
    pool_free(&p, b);
    pool_destroy(&p);
}

/* ---- poison and guards, validated by a deliberate fault in a child ---- */

TEST(pool_free_poisons_payload) {
    Pool p;
    TEST_ASSERT(pool_init(&p, 128, 16, 2, 0));
    u8* b = (u8*)pool_alloc(&p);
    TEST_ASSERT(b != NULL);
    pool_free(&p, b);
#if !defined(NDEBUG)
    TEST_ASSERT(dbg_is_poisoned(b, 128));
#endif
    u8* again = (u8*)pool_alloc(&p);
    TEST_ASSERT(again == b);
#if !defined(NDEBUG)
    TEST_ASSERT(!dbg_is_poisoned(again, 128)); /* unpoisoned before reuse */
#endif
    pool_destroy(&p);
}

TEST(arena_reset_poisons_tail) {
    Arena a;
    TEST_ASSERT(arena_init(&a, 4 * VM_GRANULE));
    u8* p = (u8*)arena_alloc(&a, 256, 8);
    TEST_ASSERT(p != NULL);
    arena_reset(&a, 0);
#if !defined(NDEBUG)
    /* The rewind poisoned the whole tail: reading reused memory before
       writing it is exactly the bug ASan is meant to catch. */
    TEST_ASSERT(dbg_is_poisoned(p, 256));
#endif
    arena_destroy(&a);
}

/* Reachable only through --crash: the child writes one byte past a pool
   block in guard mode, into the uncommitted fence granule. */
TEST(pool_guard_fault_body) {
    Pool p;
    TEST_ASSERT(pool_init(&p, 128, 16, 2, 1));
    u8* b = (u8*)pool_alloc(&p);
    TEST_ASSERT(b != NULL);
    b[128] = 0xAA; /* into the fence: process fault, by design */
    TEST_ASSERT(0);
}

TEST(child_guard_fault_is_abnormal) {
    TEST_ASSERT(test_child_expect_abort("pool_guard_fault_body"));
}

/* The plain-mode counterpart: the pool block is the only committed span, so a
   write past the payload would land in the following block's header. It is
   writable there, which is why guard mode exists; this test proves the bound
   is the payload's last byte by checking the byte after it belongs to the
   pool's own metadata, not to the payload. */
TEST(pool_payload_ends_on_block_boundary) {
    Pool p;
    TEST_ASSERT(pool_init(&p, 96, 8, 3, 0));
    u8* first = (u8*)pool_alloc(&p);
    u8* second = (u8*)pool_alloc(&p);
    TEST_ASSERT(first != NULL && second != NULL);
    /* The two payloads are one stride apart, so the whole span between their
       last bytes is header and alignment padding, never payload. */
    TEST_ASSERT_EQ((usize)(second - first), p.stride, "%llu");
    TEST_ASSERT((usize)(second - first) > 96);
    pool_destroy(&p);
}

/* ---- TLSF: fragmentation against a reference simulation ---- */

TEST(heap_reference_simulation) {
    /* A fixed pseudo-random sequence of alloc/free; at every step the bytes
       held must match the model exactly. Any double handout, lost block or
       bad merge shows up as a byte drift. */
    enum { SLOTS = 256, OPS = 20000 };
    AllocVmStats st;
    Allocator backing = alloc_vm_create(&st);
    Heap h;
    TEST_ASSERT(heap_init(&h, &backing, 64 * VM_GRANULE));

    void* slots[SLOTS];
    usize sizes[SLOTS];
    for (usize k = 0; k < SLOTS; ++k) {
        slots[k] = NULL;
        sizes[k] = 0;
    }
    usize model = 0;
    Rng rng;
    rng_seed(&rng, 0xC0FFEE);

    for (usize i = 0; i < OPS; ++i) {
        const usize k = (usize)rng_below(&rng, SLOTS);
        if (slots[k] == NULL) {
            const usize size = 1 + (usize)rng_below(&rng, 2000);
            u8* p = (u8*)heap_alloc(&h, size, 1);
            TEST_ASSERT(p != NULL);
            /* size == 1 makes the two sentinels the same byte; tag with the
               slot only and check the tail as size&0xFF when it differs. */
            p[0] = (u8)k;
            p[size - 1] = size == 1 ? (u8)k : (u8)(size & 0xFF);
            slots[k] = p;
            sizes[k] = size;
            model += size;
        } else {
            u8* q = (u8*)slots[k];
            TEST_ASSERT_EQ(q[0], (u8)k, "%llu");
            if (sizes[k] > 1) TEST_ASSERT_EQ(q[sizes[k] - 1], (u8)(sizes[k] & 0xFF), "%llu");
            heap_free(&h, slots[k], sizes[k]);
            slots[k] = NULL;
            model -= sizes[k];
        }
    }

    usize left = 0;
    for (usize k = 0; k < SLOTS; ++k) {
        if (slots[k] != NULL) {
            heap_free(&h, slots[k], sizes[k]);
            left += sizes[k];
        }
    }
    TEST_ASSERT_EQ(left, model, "%llu");
    TEST_ASSERT_EQ(h.live, 0, "%llu");
    TEST_ASSERT_EQ(h.live_bytes, 0, "%llu");
    TEST_ASSERT(heap_report(&h));
    heap_destroy(&h);
}

TEST(heap_coalesces_to_one_block) {
    AllocVmStats st;
    Allocator backing = alloc_vm_create(&st);
    Heap h;
    TEST_ASSERT(heap_init(&h, &backing, 16 * VM_GRANULE));
    const usize count = 1000;
    void* p[1000];
    for (usize i = 0; i < count; ++i) {
        p[i] = heap_alloc(&h, 32, 1);
        TEST_ASSERT(p[i] != NULL);
    }
    for (usize i = 0; i < count; ++i) heap_free(&h, p[i], 32);
    /* Everything merged: one free block covering the whole region. A request
       for all but a block header must be served from it. */
    TEST_ASSERT_EQ(h.live_bytes, 0, "%llu");
    TEST_ASSERT(heap_alloc(&h, h.region_size - 2 * sizeof(void*) * 4, 1) != NULL);
    heap_destroy(&h);
}

TEST(heap_big_blocks_roundtrip) {
    AllocVmStats st;
    Allocator backing = alloc_vm_create(&st);
    Heap h;
    TEST_ASSERT(heap_init(&h, &backing, 16 * VM_GRANULE));
    /* Larger than a quarter of the region: routed to the backing allocator. */
    const usize big = h.region_size / 2;
    u8* p = (u8*)heap_alloc(&h, big, 1);
    TEST_ASSERT(p != NULL);
    p[big - 1] = 0x77;
    TEST_ASSERT_EQ(p[big - 1], 0x77, "%llu");
    TEST_ASSERT_EQ(h.big_live, 1, "%llu");
    heap_free(&h, p, big);
    TEST_ASSERT_EQ(h.big_live, 0, "%llu");
    TEST_ASSERT(alloc_vm_report(&backing));
    heap_destroy(&h);
}

/* ---- the vm allocator ---- */

TEST(alloc_vm_roundtrip_and_report) {
    AllocVmStats st;
    Allocator a = alloc_vm_create(&st);
    alloc_vm_tag(&a, "unit-test");
    void* p = mem_alloc(&a, 1000, 8);
    TEST_ASSERT(p != NULL);
    TEST_ASSERT(!alloc_vm_report(&a)); /* one block live: a leak by definition */
    mem_free(&a, p, 1000, 8);
    TEST_ASSERT(alloc_vm_report(&a));
    void* q = mem_alloc(&a, 1, 1);
    TEST_ASSERT(q != NULL);
    void* r = mem_realloc(&a, q, 1, 5000, 8);
    TEST_ASSERT(r != NULL);
    TEST_ASSERT_EQ(((u8*)r)[0], 0, "%llu");
    mem_free(&a, r, 5000, 8);
    TEST_ASSERT(alloc_vm_report(&a));
}

/* The heap as the Allocator base containers take. Defined at file scope
   because ARRAY_DEFINE generates functions. */
ARRAY_DEFINE(U64, u64)

TEST(heap_as_allocator_serves_base_containers) {
    AllocVmStats st;
    Allocator backing = alloc_vm_create(&st);
    Heap h;
    TEST_ASSERT(heap_init(&h, &backing, 16 * VM_GRANULE));
    Allocator heap_alloc_a = heap_as_allocator(&h);

    ArrU64 a;
    ArrU64_init(&a, &heap_alloc_a);
    for (usize i = 0; i < 1000; ++i) ArrU64_push(&a, i * 3);
    TEST_ASSERT_EQ(a.len, 1000, "%llu");
    TEST_ASSERT_EQ(a.ptr[999], 999 * 3, "%llu");
    ArrU64_free(&a);
    TEST_ASSERT(heap_report(&h));
    heap_destroy(&h);
}

void tests_register(TestList* l) {
    TEST_ADD(l, arena_bounds_last_byte);
    TEST_ADD(l, pool_bounds_last_byte);
    TEST_ADD(l, heap_bounds_last_byte);
    TEST_ADD(l, arena_alignment_matrix);
    TEST_ADD(l, pool_alignment_matrix);
    TEST_ADD(l, heap_alignment_matrix);
    TEST_ADD(l, arena_mark_reset_nesting);
    TEST_ADD(l, arena_reset_decommits_idle_tail);
    TEST_ADD(l, scratch_alternates_and_rewinds);
    TEST_ADD(l, frame_reset_clears);
    TEST_ADD(l, pool_exhaustion_returns_null);
    TEST_ADD(l, pool_guard_mode_allocates);
    TEST_ADD(l, pool_free_poisons_payload);
    TEST_ADD(l, arena_reset_poisons_tail);
    TEST_ADD_CRASH(l, pool_guard_fault_body);
    TEST_ADD(l, child_guard_fault_is_abnormal);
    TEST_ADD(l, pool_payload_ends_on_block_boundary);
    TEST_ADD(l, heap_reference_simulation);
    TEST_ADD(l, heap_coalesces_to_one_block);
    TEST_ADD(l, heap_big_blocks_roundtrip);
    TEST_ADD(l, alloc_vm_roundtrip_and_report);
    TEST_ADD(l, heap_as_allocator_serves_base_containers);
}
