#ifndef CORE_SLOTMAP_H
#define CORE_SLOTMAP_H

#include "base/allocator.h"
#include "base/assert.h"
#include "base/compiler.h"
#include "base/types.h"

/* Slot map (ARCHITECTURE section 2, ROADMAP M4).

   A handle is index:32 | generation:24 | type:8; zero is never valid, so a
   zeroed struct means "no handle". Removing an element bumps its slot's
   generation, invalidating every handle that holds the old one (ABA
   protection). A slot whose generation reaches the 24-bit limit is retired
   instead of reused, so its address never aliases an old handle.

   This header owns the slots, the dense array and the deferred queue; values
   are the typed wrappers' business (slotmap_define.h). Removal is swap-remove,
   so dense iteration has no holes. A live slot is one that appears in the
   dense array: that invariant, not a per-slot tag, is what says which state a
   slot is in.

   Deferring: remove_deferred queues the handle and the element stays live and
   gettable until the flush. The queue lives in the map, not in a global
   (CLAUDE.md section 5 forbids global mutable state), so the host decides the
   barrier schedule by calling the wrapper's flush there. Flushing one entry at
   a time is what lets a wrapper move its value storage on each removal.

   Threads: no call here is thread-safe. A map belongs to the host thread or to
   one job, never both. */

typedef u64 SlotHandle;

#define SLOTMAP_INDEX_BITS 32
#define SLOTMAP_GEN_BITS   24
#define SLOTMAP_GEN_MAX    0xFFFFFFu
#define SLOTMAP_NONE       0xFFFFFFFFu /* no slot and no dense index */

STATIC_ASSERT(sizeof(SlotHandle) == 8, "a handle is one word");

static inline SlotHandle slotmap_handle_make(u32 index, u32 gen, u8 type) {
    ASSERT(gen != 0 && gen <= SLOTMAP_GEN_MAX);
    return (SlotHandle)index | ((SlotHandle)gen << SLOTMAP_INDEX_BITS) |
           ((SlotHandle)type << (SLOTMAP_INDEX_BITS + SLOTMAP_GEN_BITS));
}

static inline u32 slotmap_handle_index(SlotHandle h) { return (u32)h; }
static inline u8 slotmap_handle_type(SlotHandle h) {
    return (u8)(h >> (SLOTMAP_INDEX_BITS + SLOTMAP_GEN_BITS));
}

static inline u32 slotmap_handle_gen(SlotHandle h) {
    return (u32)((h >> SLOTMAP_INDEX_BITS) & SLOTMAP_GEN_MAX);
}

/* Debug tag of a generated map type: FNV-1a of its name, folded to 8 bits and
   never 0, so it cannot turn a live handle into an invalid one. Eight bits
   catch most cross-type use, not all; the C type of the handle catches the
   rest. Release builds check nothing (ROADMAP M4 risks). */
static inline u8 slotmap_type_tag(const char* name) {
    u32 h = 0x811C9DC5u;
    for (const char* p = name; *p != '\0'; ++p) {
        h ^= (u8)*p;
        h *= 0x01000193u;
    }
    const u8 t = (u8)(h >> 24);
    return t != 0 ? t : 1;
}

typedef struct SlotmapSlot SlotmapSlot; /* layout is slotmap.c's business */

typedef struct SlotMapRaw {
    SlotmapSlot* slots;
    SlotHandle*  deferred; /* handles queued for the flush, LIFO */
    u32*         dense;    /* dense[i] = slot index */
    u32          slot_cap;
    u32          free_head; /* SLOTMAP_NONE when empty */
    u32          dense_cap;
    u32          dense_len; /* live elements; never has holes */
    u32          deferred_cap;
    u32          deferred_len;
    u32          retired;
    Allocator*   alloc;
} SlotMapRaw;

void slotmap_raw_init(SlotMapRaw* m, Allocator* a);
void slotmap_raw_destroy(SlotMapRaw* m);

/* Appends one element; its dense index is dense_len - 1, or SLOTMAP_NONE when
   out of memory (the map is unchanged then). */
u32 slotmap_raw_insert(SlotMapRaw* m);
SlotHandle slotmap_raw_handle(const SlotMapRaw* m, u32 slot, u8 type);

/* Dense index of the handle's element, or SLOTMAP_NONE when the handle is
   dead, stale, or (assert builds) tagged with another type. A deferred element
   stays reachable until the flush. */
u32 slotmap_raw_dense(const SlotMapRaw* m, SlotHandle h, u8 type);

/* Removes now; *out_dense (optional) is the hole, and the element that used to
   be last now sits there, so a wrapper moves its values the same way. False
   for a dead or stale handle. */
b32 slotmap_raw_remove(SlotMapRaw* m, SlotHandle h, u8 type, u32* out_dense);
b32 slotmap_raw_remove_deferred(SlotMapRaw* m, SlotHandle h, u8 type);

/* One pending removal: true while an element was removed, false once drained.
   Entries whose element died or was recycled already are skipped, which is
   what keeps a duplicate queue entry harmless. */
b32 slotmap_raw_flush_one(SlotMapRaw* m, u32* out_dense);

u32 slotmap_raw_len(const SlotMapRaw* m);
u32 slotmap_raw_retired(const SlotMapRaw* m);

/* Test hook: forces a live slot's generation to `gen`, so retirement is
   reachable without 16.7M add/remove pairs. Nothing in the core calls it. */
void slotmap_raw_dbg_set_gen(SlotMapRaw* m, SlotHandle h, u32 gen);

#endif
