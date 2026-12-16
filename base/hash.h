#ifndef BASE_HASH_H
#define BASE_HASH_H

#include "base/types.h"

/* splitmix64 finalizer: full avalanche on 64-bit inputs, cheap to inline. */
static inline u64 hash_u64(u64 x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

/* FNV-1a then splitmix: FNV alone has weak high bits and no final mixing. */
static inline u64 hash_bytes(const void* data, usize len) {
    const u8* p = (const u8*)data;
    u64 h = 0xcbf29ce484222325ULL;
    for (usize i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return hash_u64(h);
}

#endif
