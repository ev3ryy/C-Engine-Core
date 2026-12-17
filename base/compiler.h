#ifndef BASE_COMPILER_H
#define BASE_COMPILER_H

/* Every compiler- and architecture-specific construct lives here so the rest
   of the code can stay plain C11 (CLAUDE.md section 2). */

#include <stdint.h>

#if !defined(__clang__)
#error "clang is the only supported compiler"
#endif

#define CACHE_LINE 64

#define NORETURN _Noreturn
#define STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#define ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define UNUSED(x) ((void)(x))

#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

/* Token pasting and stringizing in two steps, so the argument is expanded
   before it is pasted or quoted. */
#define CONCAT2(a, b) a##b
#define CONCAT(a, b) CONCAT2(a, b)
#define STRINGIFY2(x) #x
#define STRINGIFY(x) STRINGIFY2(x)

/* Runs fn(&var) when the variable goes out of scope, on every exit path.
   __COUNTER__ would be the natural unique name but is a C2y extension under
   -Wpedantic; __LINE__ is standard and good enough (say why if a zone ever
   needs to share a line). */
#define COMPILER_CLEANUP(fn) __attribute__((cleanup(fn)))
#define BREAKPOINT() __builtin_debugtrap()
#define TRAP() __builtin_trap()
#define FORCE_INLINE static inline __attribute__((always_inline))

#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define ASAN_ENABLED 1
#  endif
#endif
#ifndef ASAN_ENABLED
#  define ASAN_ENABLED 0
#endif

/* For macro-generated APIs where a given instantiation need not use every
   generated function. */
#define MAYBE_UNUSED __attribute__((unused))

#if defined(__x86_64__)
#define ARCH_X86_64 1
#endif

/* Exact (a * b) / d without a 128-bit intermediate: the quotient and the
   remainder are scaled separately, so each product stays inside 64 bits for
   the divisors used here (a clock frequency or an elapsed-ns count, both far
   below 2^32 in practice; ASSERTed). d must be nonzero. A __uint128_t version
   would need compiler-rt's __udivti3, which the link does not carry. */
static inline uint64_t mul_div_u64(uint64_t a, uint64_t b, uint64_t d) {
    return (a / d) * b + ((a % d) * b) / d;
}

/* Architecture intrinsics. CPUID and RDTSC are compiler/MS-specific, so they
   live here and nowhere else (CLAUDE.md section 2). */
#if defined(ARCH_X86_64) && defined(_WIN32)
#include <intrin.h>
static inline void cpu_cpuid(uint32_t leaf, uint32_t sub, uint32_t regs[4]) {
    int r[4];
    __cpuidex(r, (int)leaf, (int)sub);
    regs[0] = (uint32_t)r[0];
    regs[1] = (uint32_t)r[1];
    regs[2] = (uint32_t)r[2];
    regs[3] = (uint32_t)r[3];
}
static inline uint64_t cpu_rdtsc(void) { return (uint64_t)__rdtsc(); }
static inline void cpu_pause(void) { _mm_pause(); }
#elif defined(ARCH_X86_64)
static inline void cpu_pause(void) { __builtin_ia32_pause(); }
#endif

#endif
