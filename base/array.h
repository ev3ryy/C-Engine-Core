#ifndef BASE_ARRAY_H
#define BASE_ARRAY_H

#include "base/allocator.h"
#include "base/assert.h"
#include "base/compiler.h"
#include "base/types.h"

/* Growable typed array via ARRAY_DEFINE. The storage carries the allocator it
   came from, so the value can be moved and freed without threading the
   allocator through every call (CLAUDE.md section 5: no hidden allocations,
   but the provenance still travels with the data). */
typedef struct ArrayRaw {
    void* ptr;
    usize len;
    usize cap;
    Allocator* alloc;
} ArrayRaw;

/* Returns the new buffer; updates a->ptr and a->cap in place. */
void* array_grow(ArrayRaw* a, usize item_size, usize min_cap);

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
    MAYBE_UNUSED static inline void Arr##Name##_reserve(Arr##Name* a, usize min_cap) {          \
        if (min_cap <= a->cap) return;                                             \
        ArrayRaw r;                                                                \
        r.ptr = a->ptr;                                                            \
        r.len = a->len;                                                            \
        r.cap = a->cap;                                                            \
        r.alloc = a->alloc;                                                        \
        a->ptr = (T*)array_grow(&r, sizeof(T), min_cap);                           \
        a->cap = r.cap;                                                            \
    }                                                                              \
                                                                                   \
    MAYBE_UNUSED static inline void Arr##Name##_push(Arr##Name* a, T v) {                       \
        Arr##Name##_reserve(a, a->len + 1);                                        \
        a->ptr[a->len++] = v;                                                      \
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
