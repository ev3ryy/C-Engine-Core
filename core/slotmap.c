#include "core/slotmap.h"

#include "base/mem.h"

/* Slot map core (ROADMAP M4). Only bookkeeping lives here; values are the
   typed wrappers' business (slotmap_define.h).

   A slot is 8 bytes: a generation and a link. A live slot's link is its dense
   index; a free slot's link is the next free slot. Nothing tags which state a
   slot is in: the dense array does, and every live slot appears in it exactly
   once. Generation 0 is never live, which is what makes a zeroed slot invalid
   and a zero handle unusable.

   Removal swaps the last dense element into the hole (no holes to iterate
   over) and bumps the removed slot's generation (every stale handle dies at
   once). The free list is LIFO, so a just-freed slot is the next one reused.
   A slot that reaches the 24-bit generation limit retires: it leaves the free
   list, its generation drops to 0, and no later handle can carry a generation
   an old handle still holds. */

struct SlotmapSlot {
    u32 gen;  /* 1..SLOTMAP_GEN_MAX while live, 0 while free or retired */
    u32 link; /* live: dense index; free: next free slot or SLOTMAP_NONE */
};

STATIC_ASSERT(sizeof(SlotmapSlot) == 8, "a slot is two words");

#define SLOTMAP_CAP_MIN 16

void slotmap_raw_init(SlotMapRaw* m, Allocator* a) {
    ASSERT(a != NULL && a->fn != NULL);
    mem_zero(m, sizeof *m);
    m->free_head = SLOTMAP_NONE;
    m->alloc = a;
}

void slotmap_raw_destroy(SlotMapRaw* m) {
    if (m->slots != NULL) mem_free(m->alloc, m->slots, (usize)m->slot_cap * sizeof(SlotmapSlot), 8);
    if (m->dense != NULL) mem_free(m->alloc, m->dense, (usize)m->dense_cap * sizeof(u32), 4);
    if (m->deferred != NULL) {
        mem_free(m->alloc, m->deferred, (usize)m->deferred_cap * sizeof(SlotHandle), 8);
    }
    slotmap_raw_init(m, m->alloc);
}

/* One growth helper for all three tables: they differ only in element size.
   Returns the new base, or NULL leaving *cap and *ptr untouched. */
static void* slotmap_grow(Allocator* a, void* ptr, u32 cap, u32* out_cap, u32 want,
                          usize item, usize align) {
    if (want <= cap) return ptr;
    u32 n = cap ? cap : SLOTMAP_CAP_MIN;
    while (n < want) n <<= 1;
    void* p = mem_realloc(a, ptr, (usize)cap * item, (usize)n * item, align);
    if (p == NULL) return NULL;
    *out_cap = n;
    return p;
}

static b32 slotmap_reserve_slots(SlotMapRaw* m, u32 want) {
    const u32 old_cap = m->slot_cap;
    SlotmapSlot* s = (SlotmapSlot*)slotmap_grow(m->alloc, m->slots, old_cap, &m->slot_cap, want,
                                                sizeof(SlotmapSlot), 8);
    if (s == NULL) return 0;
    if (m->slot_cap == old_cap) return 1; /* nothing to initialize */
    /* The new range is born free and chained after the current head. Walking
       to the tail is O(free slots) and happens once per doubling. */
    for (u32 i = old_cap; i < m->slot_cap; ++i) {
        s[i].gen = 0;
        s[i].link = i + 1 < m->slot_cap ? i + 1 : SLOTMAP_NONE;
    }
    if (old_cap == 0 || m->free_head == SLOTMAP_NONE) {
        m->free_head = old_cap;
    } else {
        u32 t = m->free_head;
        while (s[t].link != SLOTMAP_NONE) t = s[t].link;
        s[t].link = old_cap;
    }
    m->slots = s;
    return 1;
}

static b32 slotmap_reserve_dense(SlotMapRaw* m, u32 want) {
    const u32 old_cap = m->dense_cap;
    u32* p = (u32*)slotmap_grow(m->alloc, m->dense, old_cap, &m->dense_cap, want, sizeof(u32), 4);
    if (p == NULL) return 0;
    m->dense = p;
    return 1;
}

static b32 slotmap_reserve_deferred(SlotMapRaw* m, u32 want) {
    const u32 old_cap = m->deferred_cap;
    SlotHandle* p = (SlotHandle*)slotmap_grow(m->alloc, m->deferred, old_cap, &m->deferred_cap,
                                              want, sizeof(SlotHandle), 8);
    if (p == NULL) return 0;
    m->deferred = p;
    return 1;
}

u32 slotmap_raw_insert(SlotMapRaw* m) {
    /* An empty free list means every slot is live or retired, so the slot
       array grows. Retirement leaves a hole that is never reused, which is the
       accepted cost of never aliasing an old handle. */
    if (m->free_head == SLOTMAP_NONE && !slotmap_reserve_slots(m, m->slot_cap + 1)) {
        return SLOTMAP_NONE;
    }
    /* Every reserve happens before the slot is taken, so an insert that runs
       out of memory leaves the map exactly as it was. */
    if (!slotmap_reserve_dense(m, m->dense_len + 1)) return SLOTMAP_NONE;
    ASSERT(m->free_head != SLOTMAP_NONE);

    const u32 slot = m->free_head;
    SlotmapSlot* s = &m->slots[slot];
    ASSERT(s->gen < SLOTMAP_GEN_MAX); /* a retired slot never returns to the list */
    m->free_head = s->link;

    ++s->gen; /* a slot born at 0 becomes 1 on its first insert */
    s->link = m->dense_len;

    m->dense[m->dense_len++] = slot;
    return slot;
}

SlotHandle slotmap_raw_handle(const SlotMapRaw* m, u32 slot, u8 type) {
    ASSERT(slot < m->slot_cap);
    const SlotmapSlot* s = &m->slots[slot];
    ASSERT(s->gen != 0); /* live: callers hold the slot from an insert */
    return slotmap_handle_make(slot, s->gen, type);
}

/* The handle's slot if it is still the element it named: same generation,
   still live, and its dense entry still points back at it. Retirement sets the
   generation to 0 and handles carry >= 1, so a retired slot never matches. */
static u32 slotmap_live_slot(const SlotMapRaw* m, SlotHandle h) {
    const u32 slot = slotmap_handle_index(h);
    if (slot >= m->slot_cap) return SLOTMAP_NONE;
    const SlotmapSlot* s = &m->slots[slot];
    if (s->gen == 0 || s->gen != slotmap_handle_gen(h)) return SLOTMAP_NONE;
    if (s->link >= m->dense_len || m->dense[s->link] != slot) return SLOTMAP_NONE;
    return slot;
}

u32 slotmap_raw_dense(const SlotMapRaw* m, SlotHandle h, u8 type) {
    if (h == 0) return SLOTMAP_NONE;
    /* Type tags are a debug aid only: release builds stay fast (M4 risks). */
#if ASSERT_ENABLED
    ASSERT(type == 0 || slotmap_handle_type(h) == type);
#else
    (void)type;
#endif
    const u32 slot = slotmap_live_slot(m, h);
    if (slot == SLOTMAP_NONE) return SLOTMAP_NONE;
    return m->slots[slot].link;
}

/* Bumping the generation after the dense array no longer names the slot is
   what makes handles stale; a slot past the limit retires instead. */
static void slotmap_slot_release(SlotMapRaw* m, u32 slot) {
    SlotmapSlot* s = &m->slots[slot];
    if (s->gen < SLOTMAP_GEN_MAX) {
        ++s->gen;
        s->link = m->free_head;
        m->free_head = slot;
        return;
    }
    s->gen = 0;
    s->link = SLOTMAP_NONE;
    ++m->retired;
}

/* Removes the element at `dense`: swap the last one into the hole, fix that
   element's slot, shrink, release the slot. */
static void slotmap_unlink_dense(SlotMapRaw* m, u32 slot, u32 dense) {
    const u32 last = m->dense_len - 1;
    if (dense != last) {
        const u32 moved = m->dense[last];
        m->dense[dense] = moved;
        m->slots[moved].link = dense;
    }
    --m->dense_len;
    slotmap_slot_release(m, slot);
}

b32 slotmap_raw_remove(SlotMapRaw* m, SlotHandle h, u8 type, u32* out_dense) {
    const u32 dense = slotmap_raw_dense(m, h, type);
    if (dense == SLOTMAP_NONE) return 0;
    slotmap_unlink_dense(m, slotmap_handle_index(h), dense);
    if (out_dense != NULL) *out_dense = dense;
    return 1;
}

b32 slotmap_raw_remove_deferred(SlotMapRaw* m, SlotHandle h, u8 type) {
    if (slotmap_raw_dense(m, h, type) == SLOTMAP_NONE) return 0;
    /* A duplicate entry would unlink an unrelated element on its second
       flush, so a live queued handle is not pushed twice. The scan is linear
       in the queue, which only holds elements retired at one barrier. */
    for (u32 i = 0; i < m->deferred_len; ++i) {
        if (m->deferred[i] == h) return 1;
    }
    if (!slotmap_reserve_deferred(m, m->deferred_len + 1)) return 0;
    m->deferred[m->deferred_len++] = h;
    return 1;
}

b32 slotmap_raw_flush_one(SlotMapRaw* m, u32* out_dense) {
    while (m->deferred_len > 0) {
        const SlotHandle h = m->deferred[--m->deferred_len];
        const u32 slot = slotmap_live_slot(m, h);
        if (slot == SLOTMAP_NONE) continue; /* removed directly since it was queued */
        const u32 dense = m->slots[slot].link;
        slotmap_unlink_dense(m, slot, dense);
        if (out_dense != NULL) *out_dense = dense;
        return 1;
    }
    return 0;
}

u32 slotmap_raw_len(const SlotMapRaw* m) { return m->dense_len; }

u32 slotmap_raw_retired(const SlotMapRaw* m) { return m->retired; }

void slotmap_raw_dbg_set_gen(SlotMapRaw* m, SlotHandle h, u32 gen) {
    const u32 slot = slotmap_handle_index(h);
    ASSERT(slot < m->slot_cap && m->slots[slot].gen != 0);
    ASSERT(gen >= 1 && gen <= SLOTMAP_GEN_MAX);
    m->slots[slot].gen = gen;
}
