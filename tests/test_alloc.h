#ifndef TESTS_TEST_ALLOC_H
#define TESTS_TEST_ALLOC_H

#include "base/allocator.h"
#include "base/types.h"

/* A counting allocator backed by the CRT, for tests only (the core forbids
   malloc, not tests). It detects leaks and supports fault injection through
   fail_at: when >= 0, the allocation with that zero-based index fails. */
typedef struct TestAllocStats {
    usize live_bytes;
    usize live_count;
    usize total_allocs;
    usize total_frees;
    i64   fail_at; /* -1 = never fail */
    i64   calls;   /* alloc/realloc calls seen */
} TestAllocStats;

void test_alloc_init(Allocator* a, TestAllocStats* stats);

#endif
