#ifndef TESTS_TEST_H
#define TESTS_TEST_H

/* Minimal micro-harness (ROADMAP 1.3): a static array of {name, fn} filled by
   an explicit registration call per test TU. No constructors, no linker
   sections, no external framework — ASan-friendly and plain C11. */

#include <setjmp.h>
#include <stdio.h>
#include <string.h>

#include "base/types.h"

typedef void (*TestFn)(void);

typedef struct TestEntry {
    const char* name;
    TestFn fn;
    b32 is_crash;   /* expected to abort: only ever run through --crash */
} TestEntry;

#define TEST_MAX 512

typedef struct TestList {
    TestEntry entries[TEST_MAX];
    usize count;
} TestList;

void test_list_add(TestList* l, const char* name, TestFn fn, b32 is_crash);

/* A failed check aborts only the current test: the runner wraps each test in
   setjmp and the macros longjmp out of it. setjmp/longjmp is forbidden in the
   core (CLAUDE.md 5); this harness is not the core. */
extern jmp_buf g_test_jmp;
extern const char* g_test_fail_msg;
extern const char* g_test_fail_file;
extern int g_test_fail_line;

#define TEST(name) static void test_##name(void)
#define TEST_ADD(l, name) test_list_add((l), #name, test_##name, 0)
/* Registered but never run in the suite: a child process runs it and expects
   it to die by assert/trap (ROADMAP 1.3). */
#define TEST_ADD_CRASH(l, name) test_list_add((l), #name, test_##name, 1)

#define TEST_FAIL_AT(file, line, msg)                                              \
    do {                                                                           \
        g_test_fail_msg = (msg);                                                   \
        g_test_fail_file = (file);                                                 \
        g_test_fail_line = (line);                                                 \
        longjmp(g_test_jmp, 1);                                                    \
    } while (0)

#define TEST_ASSERT(cond)                                                          \
    do {                                                                           \
        if (!(cond)) TEST_FAIL_AT(__FILE__, __LINE__, #cond);                      \
    } while (0)

#define TEST_ASSERT_MSG(cond, msg)                                                 \
    do {                                                                           \
        if (!(cond)) TEST_FAIL_AT(__FILE__, __LINE__, (msg));                      \
    } while (0)

/* fmt is the printf conversion for both operands, e.g. "%llu" for u64. */
#define TEST_ASSERT_EQ(a, b, fmt)                                                  \
    do {                                                                           \
        static char test_buf_[256];                                                \
        const long long test_a_ = (long long)(a);                                  \
        const long long test_b_ = (long long)(b);                                  \
        if (test_a_ != test_b_) {                                                  \
            snprintf(test_buf_, sizeof test_buf_, "%s == %s (got " fmt           \
                     ", want " fmt ")", #a, #b, test_a_, test_b_);                \
            TEST_FAIL_AT(__FILE__, __LINE__, test_buf_);                           \
        }                                                                          \
    } while (0)

#define TEST_FAIL(msg) TEST_FAIL_AT(__FILE__, __LINE__, (msg))

/* Runs the named crash test in a child process; true when it died abnormally. */
b32 test_child_expect_abort(const char* test_name);

/* Implemented by the test TU linked into a binary; test_main.c calls it. */
void tests_register(TestList* l);

#endif
