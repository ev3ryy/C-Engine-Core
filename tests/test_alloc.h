#ifndef TESTS_TEST_ALLOC_H
#define TESTS_TEST_ALLOC_H

#include "base/allocator.h"
#include "base/types.h"

/* A counting allocator backed by the CRT, for tests only (CLAUDE.md section 5
   forbids malloc in the core, not in tests). It also detects leaks and
   double frees crudely enough for M0's needs. */
typedef struct TestAllocStats {
    usize live_bytes;
    usize live_count;
    usize total_allocs;
    usize total_frees;
} TestAllocStats;

void test_alloc_init(Allocator* a, TestAllocStats* stats);

#endif
