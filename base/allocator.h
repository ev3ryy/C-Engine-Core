#ifndef BASE_ALLOCATOR_H
#define BASE_ALLOCATOR_H

#include "base/assert.h"
#include "base/types.h"

/* The interface only: base containers take an Allocator* but base sits below
   alloc, so the backends (arena, tlsf, pool...) live in alloc/ (ROADMAP 1.8).
   A null ptr means allocate; new_size 0 means free. */
typedef void* (*AllocFn)(void* ctx, void* ptr, usize old_size, usize new_size, usize align);

typedef struct Allocator {
    AllocFn fn;
    void* ctx;
} Allocator;

static inline void* mem_alloc(Allocator* a, usize size, usize align) {
    ASSERT(size != 0);
    return a->fn(a->ctx, NULL, 0, size, align);
}

static inline void* mem_realloc(Allocator* a, void* p, usize old_size, usize new_size, usize align) {
    ASSERT(new_size != 0);
    return a->fn(a->ctx, p, old_size, new_size, align);
}

static inline void mem_free(Allocator* a, void* p, usize size, usize align) {
    if (p == NULL) return;
    (void)a->fn(a->ctx, p, size, 0, align);
}

#endif
