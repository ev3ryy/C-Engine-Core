#ifndef BASE_ASSERT_H
#define BASE_ASSERT_H

#include "base/types.h"

#if defined(NDEBUG)
#define ASSERT_ENABLED 0
#else
#define ASSERT_ENABLED 1
#endif

/* ASSERT is dev-only; VERIFY and PANIC always fire (CLAUDE.md section 5).
   A failing VERIFY in release prints and traps: it is for "this cannot
   happen", not for input validation. */
#if ASSERT_ENABLED
#define ASSERT(cond) \
    do { if (UNLIKELY(!(cond))) assert_fail(#cond, __FILE__, __LINE__, NULL); } while (0)
#else
#define ASSERT(cond) ((void)0)
#endif

#define VERIFY(cond) \
    do { if (UNLIKELY(!(cond))) assert_fail(#cond, __FILE__, __LINE__, NULL); } while (0)
#define PANIC(msg) assert_fail(NULL, __FILE__, __LINE__, (msg))

NORETURN void assert_fail(const char* expr, const char* file, int line, const char* msg);

#endif
