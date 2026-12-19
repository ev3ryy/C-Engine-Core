#ifndef CORE_SLOTMAP_DEFINE_H
#define CORE_SLOTMAP_DEFINE_H

#include "base/array.h"
#include "base/mem.h"
#include "core/slotmap.h"

/* Typed slot maps: SLOTMAP_DEFINE(Name, T) is array-of-structs,
   SLOTMAP_DEFINE_SOA(Name) leaves value storage to the caller's parallel
   arrays. Both wrap the bookkeeping in slotmap.h, which owns handles, the
   dense index set and the deferred queue.

   The handle is a struct, so passing one map's handle to another map type is a
   compile error; the type:8 tag is the debug backstop for a handle that went
   through a bare u64.

   Values use ArrayRaw, which array_grow already takes: no second generic array
   instantiation, no duplicate layout. Removal is swap-remove, so iteration
   order is unspecified and nothing may mutate the map while iterating. */

#define SLOTMAP_TAG(Name) slotmap_type_tag(#Name)

/* Name_vals(m) is the T*; every accessor goes through it so the value column
   is one expression, not a struct field threaded through each function. */
#define SLOTMAP_VALS(Name, T, m) ((T*)(m)->vals.ptr)

#define SLOTMAP_DEFINE(Name, T)                                                     \
    typedef T CONCAT(Name, _Value);                                                  \
    typedef struct CONCAT(Slot_, Name) { SlotHandle h; } CONCAT(Slot_, Name);       \
                                                                                    \
    typedef struct Name {                                                            \
        SlotMapRaw raw;                                                              \
        ArrayRaw   vals; /* T[] */                                                   \
    } Name;                                                                          \
                                                                                    \
    MAYBE_UNUSED static inline CONCAT(Slot_, Name) CONCAT(Name, _none)(void) {      \
        CONCAT(Slot_, Name) h;                                                       \
        h.h = 0;                                                                     \
        return h;                                                                    \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline void CONCAT(Name, _init)(Name * m, Allocator* a) {   \
        slotmap_raw_init(&m->raw, a);                                                \
        array_raw_init(&m->vals, a);                                                 \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline void CONCAT(Name, _destroy)(Name * m) {              \
        array_raw_free(&m->vals, sizeof(T), _Alignof(T));                            \
        slotmap_raw_destroy(&m->raw);                                                \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline usize CONCAT(Name, _len)(const Name * m) {           \
        return m->vals.len;                                                          \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline CONCAT(Slot_, Name) CONCAT(Name, _insert)(Name * m, T v) { \
        CONCAT(Slot_, Name) h = CONCAT(Name, _none)();                               \
        if (m->vals.len + 1 > m->vals.cap &&                                         \
            array_grow(&m->vals, sizeof(T), _Alignof(T), m->vals.len + 1) == NULL) { \
            return h;                                                                \
        }                                                                            \
        const u32 slot = slotmap_raw_insert(&m->raw);                                \
        if (slot == SLOTMAP_NONE) return h;                                          \
        SLOTMAP_VALS(Name, T, m)[m->vals.len++] = v;                                 \
        h.h = slotmap_raw_handle(&m->raw, slot, SLOTMAP_TAG(Name));                  \
        return h;                                                                    \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline T* CONCAT(Name, _get)(Name * m, CONCAT(Slot_, Name) h) { \
        const u32 d = slotmap_raw_dense(&m->raw, h.h, SLOTMAP_TAG(Name));            \
        if (d == SLOTMAP_NONE) return NULL;                                          \
        ASSERT(d < m->vals.len);                                                     \
        return &SLOTMAP_VALS(Name, T, m)[d];                                         \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline u32 CONCAT(Name, _dense)(const Name * m,              \
                                                        CONCAT(Slot_, Name) h) {     \
        return slotmap_raw_dense(&m->raw, h.h, SLOTMAP_TAG(Name));                   \
    }                                                                                \
                                                                                    \
    /* Reverse: the handle of a live element, from a pointer into the map. */        \
    MAYBE_UNUSED static inline CONCAT(Slot_, Name) CONCAT(Name, _slot)(const Name * m, \
                                                                       const T* p) { \
        CONCAT(Slot_, Name) h = CONCAT(Name, _none)();                               \
        if (p == NULL || m->vals.ptr == NULL) return h;                              \
        const usize off = (usize)((const u8*)p - (const u8*)m->vals.ptr);            \
        if (off % sizeof(T) != 0 || off / sizeof(T) >= m->vals.len) return h;        \
        const u32 d = (u32)(off / sizeof(T));                                        \
        h.h = slotmap_raw_handle(&m->raw, m->raw.dense[d], SLOTMAP_TAG(Name));       \
        return h;                                                                    \
    }                                                                                \
                                                                                    \
    /* The last element moves into the hole; the caller's own rows, if any, move  */ \
    /* the same way, which is why the removal reports the hole through _remove.   */ \
    MAYBE_UNUSED static inline b32 CONCAT(Name, _remove)(Name * m, CONCAT(Slot_, Name) h) { \
        u32 hole = 0;                                                                \
        if (!slotmap_raw_remove(&m->raw, h.h, SLOTMAP_TAG(Name), &hole)) return 0;   \
        const usize last = --m->vals.len;                                            \
        if (hole != last) SLOTMAP_VALS(Name, T, m)[hole] = SLOTMAP_VALS(Name, T, m)[last]; \
        return 1;                                                                    \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline b32 CONCAT(Name, _remove_deferred)(Name * m,         \
                                                                  CONCAT(Slot_, Name) h) { \
        return slotmap_raw_remove_deferred(&m->raw, h.h, SLOTMAP_TAG(Name));         \
    }                                                                                \
                                                                                    \
    /* One flush pass, applied at the frame barrier by the host. */                   \
    MAYBE_UNUSED static inline void CONCAT(Name, _flush)(Name * m) {                \
        u32 hole = 0;                                                                \
        while (slotmap_raw_flush_one(&m->raw, &hole)) {                              \
            const usize last = --m->vals.len;                                        \
            if (hole != last) SLOTMAP_VALS(Name, T, m)[hole] = SLOTMAP_VALS(Name, T, m)[last]; \
        }                                                                            \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline T* CONCAT(Name, _at)(Name * m, usize i) {            \
        ASSERT(i < m->vals.len);                                                     \
        return &SLOTMAP_VALS(Name, T, m)[i];                                         \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline const T* CONCAT(Name, _at_const)(const Name * m, usize i) { \
        ASSERT(i < m->vals.len);                                                     \
        return &((const T*)m->vals.ptr)[i];                                          \
    }

/* Dense iteration: visits each live value with no holes. */
#define SLOTMAP_FOREACH(Name, m, var)                                               \
    for (CONCAT(Name, _Value)* var =                                                 \
             CONCAT(Name, _len)(m)                                                   \
                 ? &SLOTMAP_VALS(Name, CONCAT(Name, _Value), (m))[0]                 \
                 : NULL,                                                             \
         *CONCAT(Name, _foreach_end_) =                                             \
             CONCAT(Name, _len)(m)                                                   \
                 ? &SLOTMAP_VALS(Name, CONCAT(Name, _Value), (m))[CONCAT(Name, _len)(m)] \
                 : NULL;                                                             \
         var != CONCAT(Name, _foreach_end_); ++var)

/* Structure-of-arrays: the map owns handles and the dense set only; the caller
   keeps one array per field, indexed by dense index. Removal reports the hole
   so the caller moves its last row into it. */
#define SLOTMAP_DEFINE_SOA(Name)                                                    \
    typedef struct CONCAT(Slot_, Name) { SlotHandle h; } CONCAT(Slot_, Name);       \
    typedef struct Name { SlotMapRaw raw; } Name;                                    \
                                                                                    \
    MAYBE_UNUSED static inline CONCAT(Slot_, Name) CONCAT(Name, _none)(void) {      \
        CONCAT(Slot_, Name) h;                                                       \
        h.h = 0;                                                                     \
        return h;                                                                    \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline void CONCAT(Name, _init)(Name * m, Allocator* a) {   \
        slotmap_raw_init(&m->raw, a);                                                \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline void CONCAT(Name, _destroy)(Name * m) {              \
        slotmap_raw_destroy(&m->raw);                                                \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline usize CONCAT(Name, _len)(const Name * m) {           \
        return slotmap_raw_len(&m->raw);                                             \
    }                                                                                \
                                                                                    \
    /* The new row's dense index is len - 1; the caller fills it. */                 \
    MAYBE_UNUSED static inline CONCAT(Slot_, Name) CONCAT(Name, _insert)(Name * m) {\
        const u32 slot = slotmap_raw_insert(&m->raw);                                \
        CONCAT(Slot_, Name) h = CONCAT(Name, _none)();                               \
        if (slot != SLOTMAP_NONE) {                                                  \
            h.h = slotmap_raw_handle(&m->raw, slot, SLOTMAP_TAG(Name));              \
        }                                                                            \
        return h;                                                                    \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline u32 CONCAT(Name, _dense)(const Name * m,              \
                                                        CONCAT(Slot_, Name) h) {     \
        return slotmap_raw_dense(&m->raw, h.h, SLOTMAP_TAG(Name));                   \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline CONCAT(Slot_, Name) CONCAT(Name, _slot_at)(const Name * m, \
                                                                          u32 dense) { \
        CONCAT(Slot_, Name) h = CONCAT(Name, _none)();                               \
        if (dense >= slotmap_raw_len(&m->raw)) return h;                             \
        h.h = slotmap_raw_handle(&m->raw, m->raw.dense[dense], SLOTMAP_TAG(Name));   \
        return h;                                                                    \
    }                                                                                \
                                                                                    \
    /* *hole receives the row the caller must fill from its last row, if any. */     \
    MAYBE_UNUSED static inline b32 CONCAT(Name, _remove)(Name * m, CONCAT(Slot_, Name) h, \
                                                         u32* hole) {                \
        return slotmap_raw_remove(&m->raw, h.h, SLOTMAP_TAG(Name), hole);            \
    }                                                                                \
                                                                                    \
    MAYBE_UNUSED static inline b32 CONCAT(Name, _remove_deferred)(Name * m,         \
                                                                  CONCAT(Slot_, Name) h) { \
        return slotmap_raw_remove_deferred(&m->raw, h.h, SLOTMAP_TAG(Name));         \
    }                                                                                \
                                                                                    \
    /* One queued removal per call; SLOTMAP_NONE when the queue is drained. */       \
    MAYBE_UNUSED static inline u32 CONCAT(Name, _flush_one)(Name * m) {             \
        u32 hole = SLOTMAP_NONE;                                                     \
        (void)slotmap_raw_flush_one(&m->raw, &hole);                                 \
        return hole;                                                                 \
    }

#endif
