#ifndef BASE_COMPILER_H
#define BASE_COMPILER_H

/* Every compiler- and architecture-specific construct lives here so the rest
   of the code can stay plain C11 (CLAUDE.md section 2). */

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

#endif
