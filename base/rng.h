#ifndef BASE_RNG_H
#define BASE_RNG_H

#include "base/hash.h"
#include "base/types.h"

/* xoshiro256** seeded through splitmix64; state is caller-owned, so there is
   no global mutable state (CLAUDE.md section 5). */
typedef struct Rng {
    u64 s[4];
} Rng;

static inline u64 rng_u64(Rng* r) {
    const u64 result = ((r->s[1] * 5) << 7 | (r->s[1] * 5) >> 57) * 9;
    const u64 t = r->s[1] << 17;
    r->s[2] ^= r->s[0];
    r->s[3] ^= r->s[1];
    r->s[1] ^= r->s[2];
    r->s[0] ^= r->s[3];
    r->s[2] ^= t;
    r->s[3] = (r->s[3] << 45) | (r->s[3] >> 19);
    return result;
}

static inline void rng_seed(Rng* r, u64 seed) {
    for (int i = 0; i < 4; ++i) {
        seed += 0x9e3779b97f4a7c15ULL;
        r->s[i] = hash_u64(seed);
    }
    /* All-zero state is the one forbidden state for xoshiro. */
    if ((r->s[0] | r->s[1] | r->s[2] | r->s[3]) == 0) r->s[0] = 1;
}

/* Unbiased uniform in [0, bound) via rejection on the low bits. */
static inline u64 rng_below(Rng* r, u64 bound) {
    ASSERT(bound != 0);
    const u64 threshold = (0 - bound) % bound;
    for (;;) {
        u64 x = rng_u64(r);
        if (x >= threshold) return x % bound;
    }
}

static inline u32 rng_u32(Rng* r) { return (u32)(rng_u64(r) >> 32); }
static inline f64 rng_f64(Rng* r) { return (f64)(rng_u64(r) >> 11) * 0x1.0p-53; }
static inline f32 rng_f32(Rng* r) { return (f32)(rng_u64(r) >> 40) * 0x1.0p-24f; }

#endif
