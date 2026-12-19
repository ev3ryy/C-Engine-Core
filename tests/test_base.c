#include "base/assert.h"
#include "base/array.h"
#include "base/hash.h"
#include "base/hashmap.h"
#include "base/mem.h"
#include "base/rng.h"
#include "base/str.h"
#include "tests/test.h"
#include "tests/test_alloc.h"

/* ---- types and mem ---- */

TEST(types_sizes) {
    TEST_ASSERT_EQ(sizeof(u8), 1, "%llu");
    TEST_ASSERT_EQ(sizeof(u16), 2, "%llu");
    TEST_ASSERT_EQ(sizeof(u32), 4, "%llu");
    TEST_ASSERT_EQ(sizeof(u64), 8, "%llu");
    TEST_ASSERT_EQ(sizeof(i64), 8, "%llu");
    TEST_ASSERT_EQ(sizeof(Str), 16, "%llu");
    TEST_ASSERT_EQ(sizeof(Span), 16, "%llu");
    TEST_ASSERT_EQ(CACHE_LINE, 64, "%llu");
}

TEST(compiler_macros) {
    int arr[7];
    TEST_ASSERT_EQ(ARRAY_COUNT(arr), 7, "%llu");
    TEST_ASSERT(LIKELY(1));
    TEST_ASSERT(!UNLIKELY(0));
    TEST_ASSERT_EQ(sizeof(Str), sizeof(Str), "%llu");
    /* STR_LIT carries no NUL in len. */
    const Str s = STR_LIT("abc");
    TEST_ASSERT_EQ(s.len, 3, "%llu");
    UNUSED(s.ptr);
}

TEST(mem_align_up_down) {
    TEST_ASSERT_EQ(mem_align_up(0, 8), 0, "%llu");
    TEST_ASSERT_EQ(mem_align_up(1, 8), 8, "%llu");
    TEST_ASSERT_EQ(mem_align_up(8, 8), 8, "%llu");
    TEST_ASSERT_EQ(mem_align_up(9, 8), 16, "%llu");
    TEST_ASSERT_EQ(mem_align_down(0, 8), 0, "%llu");
    TEST_ASSERT_EQ(mem_align_down(7, 8), 0, "%llu");
    TEST_ASSERT_EQ(mem_align_down(15, 8), 8, "%llu");
    TEST_ASSERT_EQ(mem_align_down(64, 64), 64, "%llu");
}

TEST(mem_read_write_roundtrip) {
    u8 buf[8];
    mem_write_u64(buf, 0x0123456789abcdefULL);
    TEST_ASSERT_EQ(mem_read_u64(buf), 0x0123456789abcdefULL, "%llu");
    mem_write_u32(buf + 2, 0xdeadbeefu);
    TEST_ASSERT_EQ(mem_read_u32(buf + 2), 0xdeadbeefu, "%llu");
    mem_write_u16(buf, 0x1234);
    TEST_ASSERT_EQ(mem_read_u16(buf), 0x1234u, "%llu");
}

TEST(mem_is_pow2) {
    TEST_ASSERT(!mem_is_pow2(0));
    TEST_ASSERT(mem_is_pow2(1));
    TEST_ASSERT(mem_is_pow2(2));
    TEST_ASSERT(!mem_is_pow2(3));
    TEST_ASSERT(mem_is_pow2(4096));
    TEST_ASSERT(!mem_is_pow2(4097));
}

TEST(mem_copy_set_zero) {
    u8 a[16];
    mem_set(a, 0xAB, sizeof a);
    for (usize i = 0; i < sizeof a; ++i) TEST_ASSERT_EQ(a[i], 0xAB, "%llu");
    mem_set(a, 0, sizeof a);
    for (usize i = 0; i < sizeof a; ++i) TEST_ASSERT_EQ(a[i], 0, "%llu");

    u8 b[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    u8 c[8];
    mem_copy(c, b, sizeof c);
    TEST_ASSERT(memcmp(b, c, sizeof b) == 0);
    mem_zero(c, sizeof c);
    for (usize i = 0; i < sizeof c; ++i) TEST_ASSERT_EQ(c[i], 0, "%llu");
}

/* ---- allocator interface ---- */

TEST(allocator_mem_alloc_realloc_free) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);

    u8* p = (u8*)mem_alloc(&a, 64, _Alignof(max_align_t));
    TEST_ASSERT(p != NULL);
    TEST_ASSERT_EQ(st.live_count, 1, "%llu");
    TEST_ASSERT_EQ(st.live_bytes, 64, "%llu");
    mem_set(p, 0x5a, 64);

    p = (u8*)mem_realloc(&a, p, 64, 1024, _Alignof(max_align_t));
    TEST_ASSERT(p != NULL);
    TEST_ASSERT_EQ(st.live_count, 1, "%llu");
    TEST_ASSERT_EQ(st.live_bytes, 1024, "%llu");
    /* Existing bytes survive the realloc. */
    for (usize i = 0; i < 64; ++i) TEST_ASSERT_EQ(p[i], 0x5a, "%llu");

    mem_free(&a, p, 1024, _Alignof(max_align_t));
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
    TEST_ASSERT_EQ(st.total_allocs, st.total_frees, "%llu");

    /* Freeing NULL is a no-op, as containers rely on it. */
    mem_free(&a, NULL, 0, 1);
    TEST_ASSERT_EQ(st.total_frees, 1, "%llu");
}

/* ---- assert macros ---- */

TEST(assert_macros_pass_on_true) {
    ASSERT(1);
    VERIFY(1);
    ASSERT(1 + 1 == 2);
    VERIFY("non-null");
}

/* Crash tests: registered as crash-only, run in a child process by their
   wrappers below. */

TEST(assert_fires_on_false_body) { ASSERT(0); }
TEST(verify_fires_on_false_body) { VERIFY(0); }
TEST(panic_fires_body) { PANIC("expected panic"); }

TEST(assert_fires_on_false) {
    /* ASSERT is dev-only: it must fire when enabled and
       must vanish when NDEBUG is defined. VERIFY and PANIC fire in both. */
#if ASSERT_ENABLED
    TEST_ASSERT(test_child_expect_abort("assert_fires_on_false_body"));
#else
    TEST_ASSERT(!test_child_expect_abort("assert_fires_on_false_body"));
#endif
}
TEST(verify_fires_on_false) {
    TEST_ASSERT(test_child_expect_abort("verify_fires_on_false_body"));
}
TEST(panic_fires) {
    TEST_ASSERT(test_child_expect_abort("panic_fires_body"));
}

/* ---- hash ---- */

TEST(hash_avalanche_smoke) {
    /* Snowball criterion, loosely: flipping one input bit changes about half
       the output bits. A weak finalizer fails this badly. */
    for (u64 i = 0; i < 1000; ++i) {
        u64 a, b;
        mem_copy(&a, &(u64){ i }, sizeof a);
        u64 j = i ^ 1;
        mem_copy(&b, &j, sizeof b);
        const u64 diff = hash_u64(a) ^ hash_u64(b);
        int bits = 0;
        for (int k = 0; k < 64; ++k) bits += (int)((diff >> k) & 1);
        TEST_ASSERT_MSG(bits >= 16 && bits <= 48, "poor bit mixing");
    }
}

TEST(hash_bytes_stability) {
    const char s[] = "hello world";
    TEST_ASSERT_EQ(hash_bytes(s, 5), hash_bytes(s, 5), "%llu");
    TEST_ASSERT(hash_bytes(s, 5) != hash_bytes(s, 6));
    TEST_ASSERT_EQ(str_hash(str_from_parts(s, 5)), hash_bytes(s, 5), "%llu");
}

/* ---- str ---- */

TEST(str_from_cstr_and_eq) {
    const Str a = str_from_cstr("abc");
    const Str b = str_from_parts("abc", 3);
    TEST_ASSERT_EQ(a.len, 3, "%llu");
    TEST_ASSERT(str_eq(a, b));
    TEST_ASSERT(!str_eq(a, str_from_cstr("abd")));
    TEST_ASSERT(!str_eq(a, str_from_cstr("ab")));
    TEST_ASSERT(str_eq(str_from_cstr(""), str_from_cstr("")));
    TEST_ASSERT_EQ(str_from_cstr(NULL).len, 0, "%llu");
}

TEST(str_hash_stable) {
    TEST_ASSERT_EQ(str_hash(str_from_cstr("engine")), str_hash(str_from_cstr("engine")), "%llu");
    TEST_ASSERT(str_hash(str_from_cstr("engine")) != str_hash(str_from_cstr("Engine")));
}

TEST(utf8_accepts_valid) {
    TEST_ASSERT(str_is_utf8(str_from_cstr("")));
    TEST_ASSERT(str_is_utf8(str_from_cstr("hello")));
    TEST_ASSERT(str_is_utf8(str_from_cstr("\xc3\xa9")));         /* 2 bytes */
    TEST_ASSERT(str_is_utf8(str_from_cstr("\xe2\x82\xac")));     /* 3 bytes */
    TEST_ASSERT(str_is_utf8(str_from_cstr("\xf0\x9f\x98\x80"))); /* 4 bytes */
    TEST_ASSERT(str_is_utf8(str_from_cstr("a\xc3\xa9z")));
}

TEST(utf8_rejects_invalid) {
    TEST_ASSERT(!str_is_utf8(str_from_cstr("\x80")));             /* stray continuation */
    TEST_ASSERT(!str_is_utf8(str_from_cstr("\xc0\xaf")));         /* overlong 2 */
    TEST_ASSERT(!str_is_utf8(str_from_cstr("\xe0\x80\xaf")));     /* overlong 3 */
    TEST_ASSERT(!str_is_utf8(str_from_cstr("\xf0\x80\x80\xaf"))); /* overlong 4 */
    TEST_ASSERT(!str_is_utf8(str_from_cstr("\xed\xa0\x80")));     /* surrogate */
    TEST_ASSERT(!str_is_utf8(str_from_cstr("\xf4\x90\x80\x80"))); /* > U+10FFFF */
    TEST_ASSERT(!str_is_utf8(str_from_cstr("\xc3")));             /* truncated 2 */
    TEST_ASSERT(!str_is_utf8(str_from_cstr("\xe2\x82")));         /* truncated 3 */
    TEST_ASSERT(!str_is_utf8(str_from_cstr("\xf0\x9f\x98")));     /* truncated 4 */
    TEST_ASSERT(!str_is_utf8(str_from_cstr("\xff")));             /* invalid lead */
}

TEST(utf8_boundary_codepoints) {
    TEST_ASSERT(str_is_utf8(str_from_cstr("\xc2\x80")));         /* U+0080 */
    TEST_ASSERT(str_is_utf8(str_from_cstr("\xdf\xbf")));         /* U+07FF */
    TEST_ASSERT(str_is_utf8(str_from_cstr("\xe0\xa0\x80")));     /* U+0800 */
    TEST_ASSERT(str_is_utf8(str_from_cstr("\xef\xbf\xbf")));     /* U+FFFF */
    TEST_ASSERT(str_is_utf8(str_from_cstr("\xf0\x90\x80\x80"))); /* U+10000 */
    TEST_ASSERT(str_is_utf8(str_from_cstr("\xf4\x8f\xbf\xbf"))); /* U+10FFFF */
    TEST_ASSERT(!str_is_utf8(str_from_cstr("\xf4\x90\x80\x80"))); /* U+110000 */
}

/* ---- array ---- */

ARRAY_DEFINE(Int, int)

TEST(array_push_reserve_growth) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);

    ArrInt arr;
    ArrInt_init(&arr, &a);
    TEST_ASSERT_EQ(arr.len, 0, "%llu");
    for (int i = 0; i < 100; ++i) ArrInt_push(&arr, i);
    TEST_ASSERT_EQ(arr.len, 100, "%llu");
    TEST_ASSERT(arr.cap >= 100);
    for (int i = 0; i < 100; ++i) TEST_ASSERT_EQ(arr.ptr[i], i, "%llu");

    ArrInt_reserve(&arr, 1000);
    TEST_ASSERT(arr.cap >= 1000);
    for (int i = 0; i < 100; ++i) TEST_ASSERT_EQ(arr.ptr[i], i, "%llu");

    ArrInt_clear(&arr);
    TEST_ASSERT_EQ(arr.len, 0, "%llu");
    ArrInt_push(&arr, 7);
    TEST_ASSERT_EQ(arr.ptr[0], 7, "%llu");

    ArrInt_free(&arr);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
    TEST_ASSERT_EQ(st.live_bytes, 0, "%llu");
    TEST_ASSERT_EQ(st.total_allocs, st.total_frees, "%llu");
}

TEST(array_empty_free_is_safe) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);
    ArrInt arr;
    ArrInt_init(&arr, &a);
    ArrInt_free(&arr);
    TEST_ASSERT_EQ(st.total_allocs, 0, "%llu");
}

/* ---- hashmap ---- */

HASHMAP_DEFINE(U64, u64, u64, ((HashMapKeyOps){ hashmap_hash_u64, hashmap_eq_u64 }))
HASHMAP_DEFINE(S, Str, int, ((HashMapKeyOps){ hashmap_hash_str_key, hashmap_eq_str_key }))

TEST(hashmap_basic_put_get_remove) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);

    HmU64 m;
    HmU64_init(&m, &a, 0);
    for (u64 i = 0; i < 100; ++i) {
        TEST_ASSERT_MSG(HmU64_put(&m, i, i * 10), "first put must insert");
    }
    TEST_ASSERT_EQ(HmU64_len(&m), 100, "%llu");
    for (u64 i = 0; i < 100; ++i) {
        const u64* v = HmU64_get(&m, i);
        TEST_ASSERT(v != NULL);
        TEST_ASSERT_EQ(*v, i * 10, "%llu");
    }
    TEST_ASSERT(HmU64_get(&m, 100) == NULL);

    TEST_ASSERT_MSG(!HmU64_put(&m, 5, 999), "overwrite must not insert");
    TEST_ASSERT_EQ(*HmU64_get(&m, 5), 999, "%llu");
    TEST_ASSERT_EQ(HmU64_len(&m), 100, "%llu");

    for (u64 i = 0; i < 50; ++i) TEST_ASSERT(HmU64_remove(&m, i));
    TEST_ASSERT_EQ(HmU64_len(&m), 50, "%llu");
    for (u64 i = 0; i < 50; ++i) TEST_ASSERT(HmU64_get(&m, i) == NULL);
    for (u64 i = 50; i < 100; ++i) TEST_ASSERT_EQ(*HmU64_get(&m, i), i * 10, "%llu");

    /* Reinsert after tombstones must work and reclaim slots. */
    for (u64 i = 0; i < 50; ++i) HmU64_put(&m, i, i);
    TEST_ASSERT_EQ(HmU64_len(&m), 100, "%llu");

    HmU64_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

TEST(hashmap_iteration_visits_each_key_once) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);
    HmU64 m;
    HmU64_init(&m, &a, 0);
    for (u64 i = 0; i < 200; ++i) HmU64_put(&m, i * 7, i);

    u8 seen[200];
    mem_zero(seen, sizeof seen);
    HmU64_Iter it;
    HmU64_iter(&m, &it);
    u64 k;
    u64* v;
    usize n = 0;
    while (HmU64_iter_next(&it, &k, &v)) {
        TEST_ASSERT_EQ(k % 7, 0, "%llu");
        const u64 idx = k / 7;
        TEST_ASSERT(idx < 200);
        TEST_ASSERT_EQ(seen[idx], 0, "%llu");
        seen[idx] = 1;
        TEST_ASSERT_EQ(*v, idx, "%llu");
        ++n;
    }
    TEST_ASSERT_EQ(n, 200, "%llu");
    HmU64_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

static usize model_count(const u8* present, int n) {
    usize c = 0;
    for (int i = 0; i < n; ++i) c += present[i] ? 1 : 0;
    return c;
}

TEST(hashmap_random_ops_model_full) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);
    HmU64 m;
    HmU64_init(&m, &a, 0);

    enum { N = 1024 };
    u8 present[N];
    u64 value[N];
    mem_zero(present, sizeof present);
    mem_zero(value, sizeof value);

    Rng rng;
    rng_seed(&rng, 0xdeadbeef);
    for (int step = 0; step < 100000; ++step) {
        const u64 k = rng_below(&rng, N);
        switch ((int)rng_below(&rng, 3)) {
        case 0: {
            const u64 v = rng_u64(&rng);
            const b32 ins = HmU64_put(&m, k, v);
            TEST_ASSERT_MSG(ins == (present[k] ? 0 : 1), "insert flag mismatch");
            present[k] = 1;
            value[k] = v;
            break;
        }
        case 1: {
            TEST_ASSERT_MSG(HmU64_remove(&m, k) == (present[k] ? 1 : 0), "remove flag mismatch");
            present[k] = 0;
            break;
        }
        default: {
            const u64* v = HmU64_get(&m, k);
            TEST_ASSERT_MSG((v != NULL) == (present[k] != 0), "presence mismatch");
            if (v) TEST_ASSERT_MSG(*v == value[k], "value mismatch");
            break;
        }
        }
        TEST_ASSERT_MSG(HmU64_len(&m) == model_count(present, N), "len mismatch");
    }
    HmU64_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

TEST(hashmap_str_keys) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);
    HmS m;
    HmS_init(&m, &a, 0);

    const char* names[] = { "alpha", "beta", "gamma", "delta", "epsilon" };
    for (int i = 0; i < 5; ++i) HmS_put(&m, str_from_cstr(names[i]), i);

    const int* g = HmS_get(&m, str_from_cstr("gamma"));
    TEST_ASSERT(g != NULL);
    TEST_ASSERT_EQ(*g, 2, "%llu");
    TEST_ASSERT(HmS_get(&m, str_from_cstr("zeta")) == NULL);

    /* Content equality, not pointer equality: a different buffer with the
       same bytes must hit. */
    char buf[8];
    mem_copy(buf, "beta", 4);
    TEST_ASSERT_EQ(*HmS_get(&m, str_from_parts(buf, 4)), 1, "%llu");

    /* remove and len were generated for HmU64 but not exercised on HmS yet. */
    TEST_ASSERT(HmS_remove(&m, str_from_cstr("alpha")));
    TEST_ASSERT(!HmS_remove(&m, str_from_cstr("alpha")));
    TEST_ASSERT_EQ(HmS_len(&m), 4, "%llu");

    usize seen = 0;
    HmS_Iter it;
    HmS_iter(&m, &it);
    Str k;
    int* v;
    while (HmS_iter_next(&it, &k, &v)) {
        TEST_ASSERT(k.len > 0);
        (void)v;
        ++seen;
    }
    TEST_ASSERT_EQ(seen, 4, "%llu");

    HmS_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

/* ---- rng ---- */

TEST(rng_deterministic_per_seed) {
    Rng a, b;
    rng_seed(&a, 42);
    rng_seed(&b, 42);
    for (int i = 0; i < 100; ++i) TEST_ASSERT_EQ(rng_u64(&a), rng_u64(&b), "%llu");

    Rng c, d;
    rng_seed(&c, 0);
    rng_seed(&d, 0);
    int nonzero = 0;
    for (int i = 0; i < 100; ++i) {
        const u64 x = rng_u64(&c);
        TEST_ASSERT_EQ(x, rng_u64(&d), "%llu");
        nonzero += x != 0;
    }
    TEST_ASSERT(nonzero > 90);
}

TEST(rng_different_seeds_diverge) {
    Rng a, b;
    rng_seed(&a, 1);
    rng_seed(&b, 2);
    int same = 0;
    for (int i = 0; i < 64; ++i) same += rng_u64(&a) == rng_u64(&b);
    TEST_ASSERT_EQ(same, 0, "%llu");
}

TEST(rng_below_uniform_smoke) {
    Rng r;
    rng_seed(&r, 7);
    enum { BUCKETS = 16, ROUNDS = 16000 };
    int hist[BUCKETS];
    mem_zero(hist, sizeof hist);
    for (int i = 0; i < ROUNDS; ++i) ++hist[rng_below(&r, BUCKETS)];
    const int expect = ROUNDS / BUCKETS;
    for (int i = 0; i < BUCKETS; ++i) {
        /* +-25% is plenty for 16k samples. */
        TEST_ASSERT_MSG(hist[i] > expect * 3 / 4 && hist[i] < expect * 5 / 4, "skewed bucket");
    }
    TEST_ASSERT_EQ(rng_below(&r, 1), 0, "%llu");
}

TEST(rng_f64_in_unit_interval) {
    Rng r;
    rng_seed(&r, 99);
    for (int i = 0; i < 10000; ++i) {
        const f64 x = rng_f64(&r);
        TEST_ASSERT(x >= 0.0 && x < 1.0);
        const f32 y = rng_f32(&r);
        TEST_ASSERT(y >= 0.0f && y < 1.0f);
    }
}

TEST(rng_u32_matches_u64_high_half) {
    /* rng_u32 is defined as the high half of rng_u64: same seed, same stream. */
    Rng a, b;
    rng_seed(&a, 3);
    rng_seed(&b, 3);
    for (int i = 0; i < 128; ++i) {
        TEST_ASSERT_EQ(rng_u32(&a), (u32)(rng_u64(&b) >> 32), "%llu");
    }
}

/* ---- OOM and alignment contracts ---- */

TEST(array_oom_preserves_state) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);

    ArrInt arr;
    ArrInt_init(&arr, &a);
    for (int i = 0; i < 8; ++i) TEST_ASSERT(ArrInt_push(&arr, i));
    TEST_ASSERT_EQ(arr.len, 8, "%llu");
    int* old_ptr = arr.ptr;
    const usize old_cap = arr.cap;
    const usize live = st.live_count;

    /* The next allocation (grow for reserve) must fail and leave everything intact. */
    st.fail_at = st.calls;
    TEST_ASSERT(!ArrInt_reserve(&arr, 100));
    TEST_ASSERT(arr.ptr == old_ptr);
    TEST_ASSERT_EQ(arr.cap, old_cap, "%llu");
    TEST_ASSERT_EQ(arr.len, 8, "%llu");
    for (int i = 0; i < 8; ++i) TEST_ASSERT_EQ(arr.ptr[i], i, "%llu");
    TEST_ASSERT_EQ(st.live_count, live, "%llu");

    st.fail_at = -1;
    TEST_ASSERT(ArrInt_push(&arr, 42));
    TEST_ASSERT_EQ(arr.len, 9, "%llu");
    TEST_ASSERT_EQ(arr.ptr[8], 42, "%llu");
    ArrInt_free(&arr);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");

    /* First push on an empty array failing must also leave it empty. */
    ArrInt b;
    ArrInt_init(&b, &a);
    st.fail_at = st.calls;
    TEST_ASSERT(!ArrInt_push(&b, 1));
    TEST_ASSERT(b.ptr == NULL);
    TEST_ASSERT_EQ(b.len, 0, "%llu");
    st.fail_at = -1;
    ArrInt_free(&b);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

typedef struct Over64 { _Alignas(64) u8 b; } Over64;
ARRAY_DEFINE(Over, Over64)
HASHMAP_DEFINE(OverMap, u64, Over64, ((HashMapKeyOps){ hashmap_hash_u64, hashmap_eq_u64 }))

TEST(containers_honor_over_alignment) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);

    ArrOver arr;
    ArrOver_init(&arr, &a);
    for (int i = 0; i < 40; ++i) {
        Over64 v;
        v.b = (u8)i;
        TEST_ASSERT(ArrOver_push(&arr, v));
    }
    TEST_ASSERT(arr.ptr != NULL);
    TEST_ASSERT_MSG(((usize)arr.ptr % 64) == 0, "array payload is under-aligned");
    TEST_ASSERT_EQ(arr.ptr[39].b, 39, "%llu");
    ArrOver_free(&arr);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");

    HmOverMap m;
    TEST_ASSERT(HmOverMap_init(&m, &a, 0));
    for (u64 i = 0; i < 64; ++i) {
        Over64 v;
        v.b = (u8)i;
        TEST_ASSERT(HmOverMap_put(&m, i, v));
    }
    for (u64 i = 0; i < 64; ++i) {
        Over64* v = HmOverMap_get(&m, i);
        TEST_ASSERT(v != NULL);
        TEST_ASSERT_MSG(((usize)v % 64) == 0, "hashmap value is under-aligned");
        TEST_ASSERT_EQ(v->b, (u8)i, "%llu");
    }
    HmOverMap_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

TEST(hashmap_oom_preserves_state) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);

    /* Each of init's three allocations failing must leave nothing live. */
    for (int k = 0; k < 3; ++k) {
        st.fail_at = st.calls + k;
        HmU64 m;
        TEST_ASSERT(!HmU64_init(&m, &a, 0));
        HmU64_destroy(&m);
        st.fail_at = -1;
        TEST_ASSERT_EQ(st.live_count, 0, "%llu");
        TEST_ASSERT_EQ(st.live_bytes, 0, "%llu");
    }

    HmU64 m;
    TEST_ASSERT(HmU64_init(&m, &a, 0));
    for (u64 i = 0; i < 3; ++i) TEST_ASSERT(HmU64_put(&m, i, i * 10));
    const usize live = st.live_count;
    /* The 4th put triggers a rehash; failing it must keep the old map. */
    st.fail_at = st.calls;
    TEST_ASSERT(!HmU64_put(&m, 3, 30));
    TEST_ASSERT_EQ(HmU64_len(&m), 3, "%llu");
    TEST_ASSERT_EQ(st.live_count, live, "%llu");
    for (u64 i = 0; i < 3; ++i) {
        const u64* v = HmU64_get(&m, i);
        TEST_ASSERT(v != NULL);
        TEST_ASSERT_EQ(*v, i * 10, "%llu");
    }
    TEST_ASSERT(HmU64_get(&m, 3) == NULL);
    st.fail_at = -1;
    TEST_ASSERT(HmU64_put(&m, 3, 30));
    HmU64_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

void tests_register(TestList* l) {
    TEST_ADD(l, types_sizes);
    TEST_ADD(l, compiler_macros);
    TEST_ADD(l, mem_align_up_down);
    TEST_ADD(l, mem_read_write_roundtrip);
    TEST_ADD(l, mem_is_pow2);
    TEST_ADD(l, mem_copy_set_zero);
    TEST_ADD(l, allocator_mem_alloc_realloc_free);
    TEST_ADD(l, assert_macros_pass_on_true);
    TEST_ADD_CRASH(l, assert_fires_on_false_body);
    TEST_ADD_CRASH(l, verify_fires_on_false_body);
    TEST_ADD_CRASH(l, panic_fires_body);
    TEST_ADD(l, assert_fires_on_false);
    TEST_ADD(l, verify_fires_on_false);
    TEST_ADD(l, panic_fires);
    TEST_ADD(l, hash_avalanche_smoke);
    TEST_ADD(l, hash_bytes_stability);
    TEST_ADD(l, str_from_cstr_and_eq);
    TEST_ADD(l, str_hash_stable);
    TEST_ADD(l, utf8_accepts_valid);
    TEST_ADD(l, utf8_rejects_invalid);
    TEST_ADD(l, utf8_boundary_codepoints);
    TEST_ADD(l, array_push_reserve_growth);
    TEST_ADD(l, array_empty_free_is_safe);
    TEST_ADD(l, hashmap_basic_put_get_remove);
    TEST_ADD(l, hashmap_iteration_visits_each_key_once);
    TEST_ADD(l, hashmap_random_ops_model_full);
    TEST_ADD(l, hashmap_str_keys);
    TEST_ADD(l, rng_deterministic_per_seed);
    TEST_ADD(l, rng_different_seeds_diverge);
    TEST_ADD(l, rng_below_uniform_smoke);
    TEST_ADD(l, rng_f64_in_unit_interval);
    TEST_ADD(l, rng_u32_matches_u64_high_half);
    TEST_ADD(l, array_oom_preserves_state);
    TEST_ADD(l, containers_honor_over_alignment);
    TEST_ADD(l, hashmap_oom_preserves_state);
}
