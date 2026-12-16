#include "base/hashmap.h"

#include <string.h>

#include "base/hash.h"
#include "base/mem.h"

#define STATE_EMPTY 0
#define STATE_USED 1
#define STATE_DEAD 2

u64 hashmap_hash_u64(const void* key) {
    u64 v;
    mem_copy(&v, key, sizeof v);
    return hash_u64(v);
}

b32 hashmap_eq_u64(const void* a, const void* b) {
    u64 x, y;
    mem_copy(&x, a, sizeof x);
    mem_copy(&y, b, sizeof y);
    return x == y;
}

static usize hashmap_cap_for(usize want) {
    usize cap = 8;
    while (cap < want) cap <<= 1;
    return cap;
}

static usize hashmap_probe(const HashMapRaw* m, const void* key) {
    usize i = (usize)m->ops.hash(key) & (m->cap - 1);
    for (;;) {
        /* Empty slot: the key is absent. A tombstone cannot stop the probe. */
        if (m->state[i] == STATE_EMPTY) return m->cap; /* sentinel: miss */
        if (m->state[i] == STATE_USED && m->ops.eq(m->keys + i * m->key_stride, key)) return i;
        i = (i + 1) & (m->cap - 1);
    }
}

static void hashmap_rehash(HashMapRaw* m, usize new_cap) {
    u8* old_keys = m->keys;
    u8* old_vals = m->vals;
    u8* old_state = m->state;
    const usize old_cap = m->cap;

    m->keys = (u8*)mem_alloc(m->alloc, new_cap * m->key_stride, _Alignof(max_align_t));
    m->vals = (u8*)mem_alloc(m->alloc, new_cap * m->val_stride, _Alignof(max_align_t));
    m->state = (u8*)mem_alloc(m->alloc, new_cap, 1);
    mem_set(m->state, STATE_EMPTY, new_cap);
    m->cap = new_cap;
    m->tombstones = 0;

    for (usize i = 0; i < old_cap; ++i) {
        if (old_state[i] != STATE_USED) continue;
        const void* key = old_keys + i * m->key_stride;
        usize j = (usize)m->ops.hash(key) & (m->cap - 1);
        while (m->state[j] != STATE_EMPTY) j = (j + 1) & (m->cap - 1);
        mem_copy(m->keys + j * m->key_stride, key, m->key_size);
        mem_copy(m->vals + j * m->val_stride, old_vals + i * m->val_stride, m->val_size);
        m->state[j] = STATE_USED;
    }

    if (old_keys) mem_free(m->alloc, old_keys, old_cap * m->key_stride, _Alignof(max_align_t));
    if (old_vals) mem_free(m->alloc, old_vals, old_cap * m->val_stride, _Alignof(max_align_t));
    if (old_state) mem_free(m->alloc, old_state, old_cap, 1);
}

void hashmap_raw_init(HashMapRaw* m, Allocator* a, usize cap_hint,
                      usize key_size, usize val_size, HashMapKeyOps ops) {
    ASSERT(a != NULL);
    ASSERT(key_size != 0 && val_size != 0);
    ASSERT(ops.hash != NULL && ops.eq != NULL);
    m->cap = hashmap_cap_for(cap_hint < 8 ? 8 : cap_hint);
    m->len = 0;
    m->tombstones = 0;
    m->key_size = key_size;
    m->val_size = val_size;
    /* Round strides so each slot starts at least naturally aligned for the
       allocator, keeping the memcpy path safe for any K and V. */
    m->key_stride = mem_align_up(key_size, 8);
    m->val_stride = mem_align_up(val_size, 8);
    m->alloc = a;
    m->ops = ops;
    m->keys = (u8*)mem_alloc(a, m->cap * m->key_stride, _Alignof(max_align_t));
    m->vals = (u8*)mem_alloc(a, m->cap * m->val_stride, _Alignof(max_align_t));
    m->state = (u8*)mem_alloc(a, m->cap, 1);
    mem_set(m->state, STATE_EMPTY, m->cap);
}

void hashmap_raw_destroy(HashMapRaw* m) {
    if (m->keys == NULL) return;
    mem_free(m->alloc, m->keys, m->cap * m->key_stride, _Alignof(max_align_t));
    mem_free(m->alloc, m->vals, m->cap * m->val_stride, _Alignof(max_align_t));
    mem_free(m->alloc, m->state, m->cap, 1);
    m->keys = NULL;
    m->vals = NULL;
    m->state = NULL;
    m->cap = 0;
    m->len = 0;
    m->tombstones = 0;
}

void* hashmap_raw_put(HashMapRaw* m, const void* key, const void* val, b32* inserted) {
    ASSERT(m->cap != 0);
    /* Keep the load factor under 1/2 so probes stay short. */
    if ((m->len + m->tombstones + 1) * 2 >= m->cap) {
        hashmap_rehash(m, m->tombstones * 2 >= m->len ? m->cap : m->cap * 2);
    }

    usize i = (usize)m->ops.hash(key) & (m->cap - 1);
    usize first_dead = m->cap;
    for (;;) {
        if (m->state[i] == STATE_EMPTY) break;
        if (m->state[i] == STATE_DEAD) {
            if (first_dead == m->cap) first_dead = i;
        } else if (m->ops.eq(m->keys + i * m->key_stride, key)) {
            mem_copy(m->vals + i * m->val_stride, val, m->val_size);
            *inserted = 0;
            return m->vals + i * m->val_stride;
        }
        i = (i + 1) & (m->cap - 1);
    }

    if (first_dead != m->cap) {
        i = first_dead;
        --m->tombstones;
    }
    mem_copy(m->keys + i * m->key_stride, key, m->key_size);
    mem_copy(m->vals + i * m->val_stride, val, m->val_size);
    m->state[i] = STATE_USED;
    ++m->len;
    *inserted = 1;
    return m->vals + i * m->val_stride;
}

void* hashmap_raw_get(HashMapRaw* m, const void* key) {
    if (m->cap == 0) return NULL;
    const usize i = hashmap_probe(m, key);
    return i == m->cap ? NULL : m->vals + i * m->val_stride;
}

b32 hashmap_raw_remove(HashMapRaw* m, const void* key) {
    if (m->cap == 0) return 0;
    const usize i = hashmap_probe(m, key);
    if (i == m->cap) return 0;
    /* The slot becomes a tombstone: later probes still walk past it. */
    m->state[i] = STATE_DEAD;
    --m->len;
    ++m->tombstones;
    return 1;
}
