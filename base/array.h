#ifndef BASE_ARRAY_H
#define BASE_ARRAY_H

#include "base/allocator.h"
#include "base/assert.h"
#include "base/compiler.h"
#include "base/types.h"

/* Growable typed array via ARRAY_DEFINE. The storage carries the allocator it
   came from, so the value can be moved and freed without threading the
   allocator through every call (no hidden allocations; provenance still
   travels with the data). */
typedef struct ArrayRaw {
    void* ptr;
    usize len;
    usize cap;
    Allocator* alloc;
} ArrayRaw;

/* Returns the new buffer and updates a->ptr/a->cap. On failure (OOM or size
   overflow) returns NULL and leaves a untouched. */
void* array_grow(ArrayRaw* a, usize item_size, usize align, usize min_cap);

static inline void array_raw_init(ArrayRaw* a, Allocator* alloc) {
    a->ptr = NULL;
    a->len = 0;
    a->cap = 0;
    a->alloc = alloc;
}

static inline void array_raw_free(ArrayRaw* a, usize item_size, usize align) {
    if (a->ptr != NULL) mem_free(a->alloc, a->ptr, a->cap * item_size, align);
    array_raw_init(a, a->alloc);
}

/* MAYBE_UNUSED on every generated function: a unity build instantiates the
   macro for several names and a given program need not call all of them, and
   -Wunused-function would otherwise turn that into a build error. */
#define ARRAY_DEFINE(Name, T)                                                      \
    typedef struct Arr##Name {                                                     \
        T* ptr;                                                                    \
        usize len;                                                                 \
        usize cap;                                                                 \
        Allocator* alloc;                                                          \
    } Arr##Name;                                                                   \
                                                                                   \
    MAYBE_UNUSED static inline void Arr##Name##_init(Arr##Name* a, Allocator* alloc) {          \
        a->ptr = NULL;                                                             \
        a->len = 0;                                                                \
        a->cap = 0;                                                                \
        a->alloc = alloc;                                                          \
    }                                                                              \
                                                                                   \
    /* Returns 0 on OOM/overflow and keeps the old buffer and len intact. */      \
    MAYBE_UNUSED static inline b32 Arr##Name##_reserve(Arr##Name* a, usize min_cap) {          \
        if (min_cap <= a->cap) return 1;                                           \
        ArrayRaw r;                                                                \
        r.ptr = a->ptr;                                                            \
        r.len = a->len;                                                            \
        r.cap = a->cap;                                                            \
        r.alloc = a->alloc;                                                        \
        void* p = array_grow(&r, sizeof(T), _Alignof(T), min_cap);                 \
        if (p == NULL) return 0;                                                   \
        a->ptr = (T*)p;                                                            \
        a->cap = r.cap;                                                            \
        return 1;                                                                  \
    }                                                                              \
                                                                                   \
    MAYBE_UNUSED static inline b32 Arr##Name##_push(Arr##Name* a, T v) {                       \
        if (!Arr##Name##_reserve(a, a->len + 1)) return 0;                         \
        a->ptr[a->len++] = v;                                                      \
        return 1;                                                                  \
    }                                                                              \
                                                                                   \
    MAYBE_UNUSED static inline void Arr##Name##_clear(Arr##Name* a) { a->len = 0; }             \
                                                                                   \
    MAYBE_UNUSED static inline void Arr##Name##_free(Arr##Name* a) {                            \
        if (a->ptr) mem_free(a->alloc, a->ptr, a->cap * sizeof(T), _Alignof(T));   \
        a->ptr = NULL;                                                             \
        a->len = 0;                                                                \
        a->cap = 0;                                                                \
    }

#endif
