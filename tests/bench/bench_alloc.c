#include "alloc/alloc.h"

#include "base/rng.h"
#include "tests/bench/bench.h"

/* M1 benchmarks (ROADMAP M1 step 9): arena alloc against the ARCHITECTURE
   section 4 reference, TLSF and pool printed for the record. */

static void bench_arena_alloc(void* arg, usize iters) {
    Arena* a = (Arena*)arg;
    usize mark = arena_mark(a);
    for (usize i = 0; i < iters; ++i) {
        (void)arena_alloc(a, 32, 8);
    }
    arena_reset(a, mark);
}

static void bench_tlsf_alloc_free(void* arg, usize iters) {
    Heap* h = (Heap*)arg;
    for (usize i = 0; i < iters; ++i) {
        void* p = heap_alloc(h, 64, 8);
        heap_free(h, p, 64);
    }
}

static void bench_pool_alloc_free(void* arg, usize iters) {
    Pool* p = (Pool*)arg;
    for (usize i = 0; i < iters; ++i) {
        void* b = pool_alloc(p);
        pool_free(p, b);
    }
}

int main(void) {
    Arena arena;
    if (!arena_init(&arena, 256 * 1024)) return 1;
    bench_report("arena alloc (32 B, align 8)", bench_arena_alloc, &arena, 240000, 10.0);

    AllocVmStats st;
    Allocator backing = alloc_vm_create(&st);
    Heap heap;
    if (!heap_init(&heap, &backing, 16 * VM_GRANULE)) return 1;
    bench_report("tlsf alloc+free (64 B)", bench_tlsf_alloc_free, &heap, 200000, 0.0);
    heap_destroy(&heap);

    Pool pool;
    if (!pool_init(&pool, 64, 8, 512, 0)) return 1;
    bench_report("pool alloc+free (64 B)", bench_pool_alloc_free, &pool, 1000000, 0.0);
    pool_destroy(&pool);
    arena_destroy(&arena);
    return 0;
}
