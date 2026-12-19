#include "base/allocator.h"
#include "base/hashmap.h"
#include "base/mem.h"
#include "base/rng.h"
#include "tests/bench/bench.h"
#include "tests/test_alloc.h"

#include <stdlib.h>

/* The CRT-backed counting allocator allocates on every grow; that is fine for
   a lookup benchmark, which does no allocation after init. */

HASHMAP_DEFINE(U64, u64, u64, ((HashMapKeyOps){ hashmap_hash_u64, hashmap_eq_u64 }))

typedef struct Keys {
    u64* v;
    usize n;
} Keys;

static void bench_hashmap_get(void* arg, usize iters) {
    Keys* k = (Keys*)arg;
    static HmU64 m;
    static b32 init;
    if (!init) {
        TestAllocStats st;
        Allocator a;
        test_alloc_init(&a, &st);
        HmU64_init(&m, &a, k->n);
        for (usize i = 0; i < k->n; ++i) HmU64_put(&m, k->v[i], i);
        init = 1;
    }
    u64 sum = 0;
    for (usize i = 0; i < iters; ++i) {
        const u64* val = HmU64_get(&m, k->v[i % k->n]);
        sum += val != NULL;
    }
    /* Keep the loads from being optimized away. */
    if (sum == 0xdeadbeefull) printf("impossible\n");
}

int main(void) {
    enum { N = 4096 };
    Rng rng;
    rng_seed(&rng, 1234);
    u64* keys = (u64*)malloc(sizeof(u64) * N);
    if (keys == NULL) return 1;
    for (usize i = 0; i < N; ++i) keys[i] = rng_u64(&rng);

    Keys k = { keys, N };
    bench_report("hashmap get (u64 key)", bench_hashmap_get, &k, 1000000, 0.0);
    free(keys);
    return bench_failed();
}
