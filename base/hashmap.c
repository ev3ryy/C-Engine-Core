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

static usize hm_align_max(usize a) {
    return a > _Alignof(max_align_t) ? a : _Alignof(max_align_t);
}

static b32 hm_mul(usize a, usize b, usize* out) {
    if (b != 0 && a > (usize)-1 / b) return 0;
    *out = a * b;
    return 1;
}

static usize hashmap_cap_for(usize want) {
    usize cap = 8;
    while (cap < want) {
        if (cap > (usize)-1 / 2) return 0;
        cap <<= 1;
    }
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

static b32 hashmap_rehash(HashMapRaw* m, usize new_cap) {
    usize key_bytes = 0;
    usize val_bytes = 0;
    if (new_cap == 0 || !hm_mul(new_cap, m->key_stride, &key_bytes) ||
        !hm_mul(new_cap, m->val_stride, &val_bytes)) {
        return 0;
    }
    const usize key_align = hm_align_max(m->key_align);
    const usize val_align = hm_align_max(m->val_align);

    u8* new_keys = (u8*)mem_alloc(m->alloc, key_bytes, key_align);
    if (new_keys == NULL) return 0;
    u8* new_vals = (u8*)mem_alloc(m->alloc, val_bytes, val_align);
    if (new_vals == NULL) {
        mem_free(m->alloc, new_keys, key_bytes, key_align);
        return 0;
    }
    u8* new_state = (u8*)mem_alloc(m->alloc, new_cap, 1);
    if (new_state == NULL) {
        mem_free(m->alloc, new_vals, val_bytes, val_align);
        mem_free(m->alloc, new_keys, key_bytes, key_align);
        return 0;
    }
    mem_set(new_state, STATE_EMPTY, new_cap);

    u8* old_keys = m->keys;
    u8* old_vals = m->vals;
    u8* old_state = m->state;
    const usize old_cap = m->cap;

    m->keys = new_keys;
    m->vals = new_vals;
    m->state = new_state;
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

    if (old_keys) mem_free(m->alloc, old_keys, old_cap * m->key_stride, key_align);
    if (old_vals) mem_free(m->alloc, old_vals, old_cap * m->val_stride, val_align);
    if (old_state) mem_free(m->alloc, old_state, old_cap, 1);
    return 1;
}

b32 hashmap_raw_init(HashMapRaw* m, Allocator* a, usize cap_hint,
                     usize key_size, usize val_size, usize key_align, usize val_align,
                     HashMapKeyOps ops) {
    ASSERT(a != NULL);
    ASSERT(key_size != 0 && val_size != 0);
    ASSERT(ops.hash != NULL && ops.eq != NULL);
    ASSERT(mem_is_pow2(key_align) && mem_is_pow2(val_align));

    mem_zero(m, sizeof *m);
    m->key_size = key_size;
    m->val_size = val_size;
    m->key_align = key_align;
    m->val_align = val_align;
    m->key_stride = mem_align_up(key_size, key_align > 8 ? key_align : 8);
    m->val_stride = mem_align_up(val_size, val_align > 8 ? val_align : 8);
    m->alloc = a;
    m->ops = ops;
    const usize cap = hashmap_cap_for(cap_hint < 8 ? 8 : cap_hint);
    if (cap == 0) return 0;
    usize key_bytes = 0;
    usize val_bytes = 0;
    if (!hm_mul(cap, m->key_stride, &key_bytes) || !hm_mul(cap, m->val_stride, &val_bytes)) {
        return 0;
    }
    m->keys = (u8*)mem_alloc(a, key_bytes, hm_align_max(key_align));
    if (m->keys == NULL) return 0;
    m->vals = (u8*)mem_alloc(a, val_bytes, hm_align_max(val_align));
    if (m->vals == NULL) {
        mem_free(a, m->keys, key_bytes, hm_align_max(key_align));
        m->keys = NULL;
        return 0;
    }
    m->state = (u8*)mem_alloc(a, cap, 1);
    if (m->state == NULL) {
        mem_free(a, m->vals, val_bytes, hm_align_max(val_align));
        mem_free(a, m->keys, key_bytes, hm_align_max(key_align));
        m->keys = NULL;
        m->vals = NULL;
        return 0;
    }
    mem_set(m->state, STATE_EMPTY, cap);
    m->cap = cap;
    return 1;
}

void hashmap_raw_destroy(HashMapRaw* m) {
    if (m->keys != NULL) {
        mem_free(m->alloc, m->keys, m->cap * m->key_stride, hm_align_max(m->key_align));
        m->keys = NULL;
    }
    if (m->vals != NULL) {
        mem_free(m->alloc, m->vals, m->cap * m->val_stride, hm_align_max(m->val_align));
        m->vals = NULL;
    }
    if (m->state != NULL) {
        mem_free(m->alloc, m->state, m->cap, 1);
        m->state = NULL;
    }
    m->cap = 0;
    m->len = 0;
    m->tombstones = 0;
}

void* hashmap_raw_put(HashMapRaw* m, const void* key, const void* val, b32* inserted) {
    ASSERT(m->cap != 0);
    /* Keep the load factor under 1/2 so probes stay short. */
    if (m->len + m->tombstones + 1 >= m->cap / 2) {
        usize new_cap = m->tombstones * 2 >= m->len ? m->cap : m->cap * 2;
        if (new_cap < m->cap || !hashmap_rehash(m, new_cap)) return NULL;
        /* Rehash may have shrunk or grown; re-probe below. */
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
