#ifndef BASE_TYPES_H
#define BASE_TYPES_H

#include <stddef.h>
#include <stdint.h>

#include "base/compiler.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;
typedef float f32;
typedef double f64;
typedef size_t usize;
typedef ptrdiff_t isize;

/* Bool as i32, not _Bool, so the ABI is predictable across plugins. */
typedef i32 b32;

/* ptr + len, never NUL-terminated (CLAUDE.md section 5). */
typedef struct Str {
    const char* ptr;
    usize len;
} Str;

typedef struct Span {
    void* ptr;
    usize len;
} Span;

#define STR_LIT(s) { s, sizeof(s) - 1 }

STATIC_ASSERT(sizeof(void*) == 8, "64-bit pointers assumed");
STATIC_ASSERT(sizeof(Str) == 16, "Str is two words");
STATIC_ASSERT(sizeof(Span) == 16, "Span is two words");

#endif
