#include "alloc/alloc.h"
#include "core/slotmap.h"
#include "core/slotmap_define.h"

#include "tests/bench/bench.h"

/* M4 benchmark (ROADMAP M4): slot map lookup against the ARCHITECTURE section
   4 reference of 2-3 ns.

   The bench binary does not link tests/test_alloc.c (it is CRT-backed and only
   there for the test suites), so it carries its own vm-backed allocator from
   alloc/alloc.h. The map is populated once and only get is timed: the number
   is the handle check plus the dense indirection, not insert cost. */

typedef struct BenchEntity {
    u32 id;
    u32 pad;
} BenchEntity;

SLOTMAP_DEFINE(BenchMap, BenchEntity)

enum { BENCH_N = 4096 };

typedef struct LookupArg {
    BenchMap* map;
    Slot_BenchMap* handles;
    u32        count;
} LookupArg;

/* Volatile so the loads are not optimized out; the compiler cannot know the
   handles resolve. */
static void bench_lookup(void* arg, usize iters) {
    LookupArg* a = (LookupArg*)arg;
    u64 sum = 0;
    for (usize i = 0; i < iters; ++i) {
        const u32 k = (u32)(i % a->count);
        const BenchEntity* v = BenchMap_get(a->map, a->handles[k]);
        if (v != NULL) sum += v->id;
    }
    volatile u64 sink = sum;
    (void)sink;
}

int main(void) {
    AllocVmStats st;
    Allocator alloc = alloc_vm_create(&st);

    static BenchMap map;
    static Slot_BenchMap handles[BENCH_N];
    BenchMap_init(&map, &alloc);
    for (u32 i = 0; i < BENCH_N; ++i) {
        handles[i] = BenchMap_insert(&map, (BenchEntity){ i, 0 });
        if (handles[i].h == 0) return 1;
    }

    LookupArg arg;
    arg.map = &map;
    arg.handles = handles;
    arg.count = BENCH_N;

    bench_report("slotmap get (4096 live)", bench_lookup, &arg, 4000000, 3.0);

    BenchMap_destroy(&map);
    printf("alloc after destroy: %llu live blocks\n", (unsigned long long)(st.allocs > st.frees ? st.allocs - st.frees : 0));
    return 0;
}
