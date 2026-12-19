#ifndef BASE_HASHMAP_H
#define BASE_HASHMAP_H

#include "base/allocator.h"
#include "base/assert.h"
#include "base/str.h"
#include "base/compiler.h"
#include "base/types.h"

/* Open addressing with linear probing and tombstones; keys and values are
   stored byte-wise via memcpy with strides rounded to their alignment, so the
   generated typed API returns properly aligned pointers for any K and V. */
typedef struct HashMapKeyOps {
    u64 (*hash)(const void* key);
    b32 (*eq)(const void* a, const void* b);
} HashMapKeyOps;

typedef struct HashMapRaw {
    u8* keys;      /* cap slots, key_size bytes each at key_stride */
    u8* vals;      /* cap slots, val_size bytes each at val_stride */
    u8* state;     /* 0 empty, 1 used, 2 tombstone */
    usize cap;
    usize len;
    usize tombstones;
    usize key_size;
    usize val_size;
    usize key_stride;
    usize val_stride;
    usize key_align;
    usize val_align;
    Allocator* alloc;
    HashMapKeyOps ops;
} HashMapRaw;

/* Returns 1 on success; on failure the map is left empty and destroyed. */
b32 hashmap_raw_init(HashMapRaw* m, Allocator* a, usize cap_hint,
                     usize key_size, usize val_size, usize key_align, usize val_align,
                     HashMapKeyOps ops);
void hashmap_raw_destroy(HashMapRaw* m);
/* Returns the value slot and sets *inserted (1 new key, 0 overwritten).
   Returns NULL on OOM/overflow without modifying the map. */
void* hashmap_raw_put(HashMapRaw* m, const void* key, const void* val, b32* inserted);
void* hashmap_raw_get(HashMapRaw* m, const void* key);
b32 hashmap_raw_remove(HashMapRaw* m, const void* key);

/* Key ops for the key types base itself uses. */
u64 hashmap_hash_u64(const void* key);
b32 hashmap_eq_u64(const void* a, const void* b);
MAYBE_UNUSED static inline u64 hashmap_hash_str_key(const void* key) { return str_hash(*(const Str*)key); }
MAYBE_UNUSED static inline b32 hashmap_eq_str_key(const void* a, const void* b) {
    return str_eq(*(const Str*)a, *(const Str*)b);
}

/* HASHMAP_DEFINE(Name, K, V, KEY_OPS) where KEY_OPS is a HashMapKeyOps value,
   e.g. ((HashMapKeyOps){ hashmap_hash_u64, hashmap_eq_u64 }). */
#define HASHMAP_DEFINE(Name, K, V, KEY_OPS)                                        \
    typedef struct Hm##Name { HashMapRaw raw; } Hm##Name;                          \
    typedef struct Hm##Name##_Iter { Hm##Name* m; usize i; } Hm##Name##_Iter;      \
                                                                                   \
    MAYBE_UNUSED static inline b32 Hm##Name##_init(Hm##Name* m, Allocator* a, usize cap_hint) { \
        HashMapRaw raw;                                                            \
        if (!hashmap_raw_init(&raw, a, cap_hint, sizeof(K), sizeof(V),            \
                              _Alignof(K), _Alignof(V), (KEY_OPS))) {              \
            m->raw = raw;                                                          \
            return 0;                                                              \
        }                                                                          \
        m->raw = raw;                                                              \
        return 1;                                                                  \
    }                                                                              \
                                                                                   \
    MAYBE_UNUSED static inline void Hm##Name##_destroy(Hm##Name* m) { hashmap_raw_destroy(&m->raw); } \
                                                                                   \
    MAYBE_UNUSED static inline b32 Hm##Name##_put(Hm##Name* m, K key, V val) {                  \
        b32 inserted = 0;                                                          \
        if (hashmap_raw_put(&m->raw, &key, &val, &inserted) == NULL) return 0;     \
        return inserted;                                                           \
    }                                                                              \
                                                                                   \
    MAYBE_UNUSED static inline V* Hm##Name##_get(Hm##Name* m, K key) {                          \
        return (V*)hashmap_raw_get(&m->raw, &key);                                 \
    }                                                                              \
                                                                                   \
    MAYBE_UNUSED static inline b32 Hm##Name##_remove(Hm##Name* m, K key) {                      \
        return hashmap_raw_remove(&m->raw, &key);                                  \
    }                                                                              \
                                                                                   \
    MAYBE_UNUSED static inline usize Hm##Name##_len(Hm##Name* m) { return m->raw.len; }        \
                                                                                   \
    MAYBE_UNUSED static inline void Hm##Name##_iter(Hm##Name* m, Hm##Name##_Iter* it) {         \
        it->m = m;                                                                 \
        it->i = 0;                                                                 \
    }                                                                              \
                                                                                   \
    /* Returns 0 at the end. *val points into the map's storage; *key is copied. */ \
    MAYBE_UNUSED static inline b32 Hm##Name##_iter_next(Hm##Name##_Iter* it, K* key, V** val) { \
        HashMapRaw* r = &it->m->raw;                                               \
        while (it->i < r->cap) {                                                   \
            const usize i = it->i++;                                               \
            if (r->state[i] != 1) continue;                                        \
            mem_copy(key, r->keys + i * r->key_stride, sizeof(K));                 \
            *val = (V*)(r->vals + i * r->val_stride);                              \
            return 1;                                                              \
        }                                                                          \
        return 0;                                                                  \
    }

#endif
