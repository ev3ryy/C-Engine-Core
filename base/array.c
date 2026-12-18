#include "base/array.h"

/* Growth policy: at least 8 and always at least double, so push is amortized
   O(1) and small arrays do not thrash the allocator. A failed grow leaves the
   old buffer and capacity untouched: it returns NULL and the caller keeps what
   it had, rather than losing the pointer to a still-live allocation. */
void* array_grow(ArrayRaw* a, usize item_size, usize min_cap) {
    ASSERT(a->alloc != NULL);
    ASSERT(a->alloc->fn != NULL);
    usize new_cap = a->cap ? a->cap * 2 : 8;
    if (new_cap < min_cap) new_cap = min_cap;
    const usize old_bytes = a->cap * item_size;
    const usize new_bytes = new_cap * item_size;
    void* p = a->ptr
        ? mem_realloc(a->alloc, a->ptr, old_bytes, new_bytes, _Alignof(max_align_t))
        : mem_alloc(a->alloc, new_bytes, _Alignof(max_align_t));
    if (p == NULL) return NULL;
    a->ptr = p;
    a->cap = new_cap;
    return p;
}
