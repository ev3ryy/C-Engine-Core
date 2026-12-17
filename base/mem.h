#ifndef BASE_MEM_H
#define BASE_MEM_H

#include <string.h>

#include "base/assert.h"
#include "base/types.h"

static inline void mem_copy(void* dst, const void* src, usize n) { memcpy(dst, src, n); }
static inline void mem_set(void* p, int v, usize n) { memset(p, v, n); }
static inline void mem_zero(void* p, usize n) { memset(p, 0, n); }

static inline b32 mem_is_pow2(usize x) { return x != 0 && (x & (x - 1)) == 0; }

static inline usize mem_align_up(usize v, usize a) {
    ASSERT(mem_is_pow2(a));
    return (v + (a - 1)) & ~(a - 1);
}

static inline usize mem_align_down(usize v, usize a) {
    ASSERT(mem_is_pow2(a));
    return v & ~(a - 1);
}

/* Bit scans come from __builtin_clz/ctz, which are compiler extensions, so
   they are wrapped here where the rest of the code can stay plain C11.
   x must be nonzero. */
static inline u32 bits_msb(u64 x) { return 63u - (u32)__builtin_clzll(x); }
static inline u32 bits_lsb(u64 x) { return (u32)__builtin_ctzll(x); }

/* Type punning goes through memcpy, never through a reinterpret cast
   (CLAUDE.md section 3, strict aliasing). */
static inline u16 mem_read_u16(const void* p) { u16 v; memcpy(&v, p, sizeof v); return v; }
static inline u32 mem_read_u32(const void* p) { u32 v; memcpy(&v, p, sizeof v); return v; }
static inline u64 mem_read_u64(const void* p) { u64 v; memcpy(&v, p, sizeof v); return v; }

static inline void mem_write_u16(void* p, u16 v) { memcpy(p, &v, sizeof v); }
static inline void mem_write_u32(void* p, u32 v) { memcpy(p, &v, sizeof v); }
static inline void mem_write_u64(void* p, u64 v) { memcpy(p, &v, sizeof v); }

#endif
