#include "core/events.h"

#include <string.h>

#include "base/assert.h"
#include "base/hash.h"
#include "base/mem.h"
#include "platform/platform.h"

/* Event bus internals (ROADMAP M6).

   A ring is a byte ring with monotonic counters, the same shape as the
   profiler's record ring: the writer owns `write` and publishes each record
   with one release store, the flusher owns `read` and publishes its progress
   the same way. There is no lock and no read-modify-write on the posting path.

   A record is an 8-byte header {type_slot, size} followed by the payload, and
   it may wrap. The writer never overwrites unread bytes (a full ring drops),
   so neither side needs to copy an entry in two steps: both direction-only
   copies below exist only to walk the wrap.

   The flusher copies a payload out of the ring into `stage` before delivering
   it, because a handler needs one contiguous pointer and a record may wrap.
   `stage` is the bus's own arena, reset at the start of every flush, so memory
   is bounded by one frame's delivered bytes. ARCHITECTURE section 2 puts the
   payload in the frame arena; the bus keeps its own arena because the host
   loop has no arena-reset phase yet (M7/M8 adds it) and a worker's frame arena
   has no reset point at all, so a frame-arena payload would either grow
   without a bound or be freed before the next flush.

   Type slots are never reused: there is no unregister, and the M8 reload path
   only ever adds types, so a queued record's slot always resolves to the type
   that posted it. */

#define EV_REC_HDR 8
#define EV_RING_MIN 64

struct EvRing {
    Events* bus;
    u8*     base;
    u32     cap;     /* power of two */
    u32     claimed; /* atomic: CAS in attach */
    u64     write;   /* atomic: release by writers, acquire by the flusher */
    u64     read;    /* atomic: release by the flusher, acquire by writers */
};

struct Events {
    Allocator*  alloc;
    EventsConfig cfg;
    EvRing*     rings; /* cfg.max_threads; ring 0 is the frame context's */

    EventType* types; /* cfg.max_types, never moved once handed out */
    u64*       ht_hash; /* full id; meaningful where ht_slot != 0 */
    u32*       ht_slot; /* type_slot + 1; 0 = empty */
    u32        ht_mask;
    u32        type_count;

    Arena     stage; /* delivered payloads; reset at the start of every flush */
    ThreadCtx* main_ctx;
    u32        main_tid;
    u32        flushing;
    u32        delivering; /* > 0 inside a handler */

    u64 posted;    /* atomic: any thread */
    u64 dropped;   /* atomic: any thread */
    u64 delivered; /* frame thread only */
};

EventsConfig events_config_default(void) {
    EventsConfig c;
    c.ring_cap = 16 * 1024;
    c.max_types = 128;
    c.max_threads = 64;
    c.stage_reserve = 1024 * 1024;
    return c;
}

/* ---- ring byte copy, wrap-aware ---- */

/* off is absolute, so the split falls inside the ring rather than at a page
   boundary; both helpers copy at most two runs. */
static void ev_ring_put(EvRing* r, u64 off, const void* src, usize n) {
    const usize mask = r->cap - 1;
    const usize start = (usize)off & mask;
    const usize first = r->cap - start < n ? r->cap - start : n;
    mem_copy(r->base + start, src, first);
    if (first < n) mem_copy(r->base, (const u8*)src + first, n - first);
}

static void ev_ring_get(const EvRing* r, u64 off, void* dst, usize n) {
    const usize mask = r->cap - 1;
    const usize start = (usize)off & mask;
    const usize first = r->cap - start < n ? r->cap - start : n;
    mem_copy(dst, r->base + start, first);
    if (first < n) mem_copy((u8*)dst + first, r->base, n - first);
}

/* ---- lifetime ---- */

static u32 ev_next_pow2(u32 v) {
    u32 p = EV_RING_MIN;
    while (p < v) p <<= 1;
    return p;
}

Events* events_init(Allocator* a, const EventsConfig* cfg) {
    ASSERT(a != NULL && a->fn != NULL);
    EventsConfig def;
    if (cfg == NULL) {
        def = events_config_default();
        cfg = &def;
    }
    if (!mem_is_pow2(cfg->ring_cap) || cfg->ring_cap < EV_RING_MIN || cfg->max_types == 0 ||
        cfg->max_threads == 0 || cfg->stage_reserve == 0) {
        return NULL;
    }

    Events* ev = (Events*)mem_alloc(a, sizeof *ev, 16);
    if (ev == NULL) return NULL;
    mem_zero(ev, sizeof *ev);
    ev->alloc = a;
    ev->cfg = *cfg;

    ev->rings = (EvRing*)mem_alloc(a, sizeof(EvRing) * cfg->max_threads, 16);
    ev->types = (EventType*)mem_alloc(a, sizeof(EventType) * cfg->max_types, 16);
    ev->ht_mask = ev_next_pow2(cfg->max_types * 2) - 1;
    ev->ht_hash = (u64*)mem_alloc(a, sizeof(u64) * (ev->ht_mask + 1), 8);
    ev->ht_slot = (u32*)mem_alloc(a, sizeof(u32) * (ev->ht_mask + 1), 4);
    if (ev->rings == NULL || ev->types == NULL || ev->ht_hash == NULL || ev->ht_slot == NULL) {
        goto fail;
    }
    mem_zero(ev->rings, sizeof(EvRing) * cfg->max_threads);
    mem_zero(ev->types, sizeof(EventType) * cfg->max_types);
    mem_zero(ev->ht_hash, sizeof(u64) * (ev->ht_mask + 1));
    mem_zero(ev->ht_slot, sizeof(u32) * (ev->ht_mask + 1));

    /* Rings live for the bus's whole life: a worker that detaches can leave
       records behind, and the next flush still has to read them. */
    for (u32 i = 0; i < cfg->max_threads; ++i) {
        EvRing* r = &ev->rings[i];
        r->bus = ev;
        r->base = (u8*)mem_alloc(a, cfg->ring_cap, EV_RING_MIN);
        if (r->base == NULL) goto fail;
        r->cap = cfg->ring_cap;
    }
    if (!arena_init(&ev->stage, cfg->stage_reserve)) goto fail;
    return ev;

fail:
    if (ev->rings != NULL) {
        for (u32 i = 0; i < cfg->max_threads; ++i) {
            if (ev->rings[i].base != NULL) mem_free(a, ev->rings[i].base, cfg->ring_cap, EV_RING_MIN);
        }
        mem_free(a, ev->rings, sizeof(EvRing) * cfg->max_threads, 16);
    }
    if (ev->types != NULL) mem_free(a, ev->types, sizeof(EventType) * cfg->max_types, 16);
    if (ev->ht_hash != NULL) mem_free(a, ev->ht_hash, sizeof(u64) * (ev->ht_mask + 1), 8);
    if (ev->ht_slot != NULL) mem_free(a, ev->ht_slot, sizeof(u32) * (ev->ht_mask + 1), 4);
    mem_free(a, ev, sizeof *ev, 16);
    return NULL;
}

void events_shutdown(Events* ev) {
    if (ev == NULL) return;
    for (u32 i = 0; i < ev->cfg.max_threads; ++i) {
        const EvRing* r = &ev->rings[i];
        /* A live writer would store through a freed ring, and a record still
           in the ring would be lost without a trace. Flush and detach first. */
        VERIFY(r->claimed == 0);
        VERIFY(__atomic_load_n(&r->write, __ATOMIC_ACQUIRE) ==
               __atomic_load_n(&r->read, __ATOMIC_ACQUIRE));
    }
    Allocator* a = ev->alloc;
    for (u32 i = 0; i < ev->cfg.max_threads; ++i) {
        mem_free(a, ev->rings[i].base, ev->cfg.ring_cap, EV_RING_MIN);
    }
    arena_destroy(&ev->stage);
    mem_free(a, ev->rings, sizeof(EvRing) * ev->cfg.max_threads, 16);
    mem_free(a, ev->types, sizeof(EventType) * ev->cfg.max_types, 16);
    mem_free(a, ev->ht_hash, sizeof(u64) * (ev->ht_mask + 1), 8);
    mem_free(a, ev->ht_slot, sizeof(u32) * (ev->ht_mask + 1), 4);
    mem_free(a, ev, sizeof *ev, 16);
}

/* ---- attachment ---- */

static b32 ev_ring_claim(EvRing* r, ThreadCtx* ctx) {
    u32 expected = 0;
    if (!__atomic_compare_exchange_n(&r->claimed, &expected, 1u, 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        return 0;
    }
    ctx->ev = r;
    return 1;
}

b32 events_attach_main(Events* ev, ThreadCtx* ctx) {
    ASSERT(ev != NULL && ctx != NULL);
    if (ev->main_ctx != NULL || ctx->ev != NULL) return 0;
    if (!ev_ring_claim(&ev->rings[0], ctx)) return 0;
    ev->main_ctx = ctx;
    ev->main_tid = platform_thread_id();
    return 1;
}

b32 events_attach(Events* ev, ThreadCtx* ctx) {
    ASSERT(ev != NULL && ctx != NULL);
    if (ctx->ev != NULL) return 0;
    for (u32 i = 1; i < ev->cfg.max_threads; ++i) {
        if (ev_ring_claim(&ev->rings[i], ctx)) return 1;
    }
    return 0;
}

void events_detach(Events* ev, ThreadCtx* ctx) {
    ASSERT(ev != NULL && ctx != NULL);
    EvRing* r = ctx->ev;
    if (r == NULL) return; /* already detached */
    ASSERT(r->bus == ev);
    if (r == &ev->rings[0]) {
        /* The frame ring is the one the host posts through; leaving records in
           it would put them past the last flush the caller promised. */
        ASSERT(__atomic_load_n(&r->write, __ATOMIC_ACQUIRE) ==
               __atomic_load_n(&r->read, __ATOMIC_ACQUIRE));
        ev->main_ctx = NULL;
        ev->main_tid = 0;
    }
    ctx->ev = NULL;
    __atomic_store_n(&r->claimed, 0, __ATOMIC_RELEASE);
}

/* ---- types ---- */

/* Hash slot for id: the low bits of a splitmix-mixed value, so the mask below
   is not applied to a hash whose low bits are weak. */
static u32 ev_ht_home(u64 id, u32 mask) { return (u32)(hash_u64(id) & mask); }

static EventType* ev_type_at(Events* ev, u32 slot) { return &ev->types[slot]; }

/* Looks the id up, distinguishing "found this name" from "someone else holds
   the id": the first is the same type again, the second is refused. */
static EventType* ev_register_impl(Events* ev, const char* name, usize len, usize size, u64 id) {
    u32 slot = ev_ht_home(id, ev->ht_mask);
    while (ev->ht_slot[slot] != 0) {
        const u32 ts = ev->ht_slot[slot] - 1;
        EventType* t = ev_type_at(ev, ts);
        if (t->id == id) {
            if (t->name.len == len && memcmp(t->name.ptr, name, len) == 0) return t;
            return NULL; /* a second name with the same id: refused, not aliased */
        }
        slot = (slot + 1) & ev->ht_mask;
    }
    if (ev->type_count >= ev->cfg.max_types) return NULL;

    EventType* t = ev_type_at(ev, ev->type_count);
    mem_zero(t, sizeof *t);
    t->id = id;
    t->size = size;
    mem_copy(t->name_buf, name, len);
    t->name_buf[len] = '\0'; /* len <= EVENTS_NAME_MAX, so the byte exists */
    t->name.ptr = t->name_buf;
    t->name.len = len;
    t->bus = ev;
    t->type_slot = ev->type_count++;
    ev->ht_hash[slot] = id;
    ev->ht_slot[slot] = t->type_slot + 1;
    return t;
}

static EventType* ev_register(Events* ev, const char* name, usize size, b32 use_id, u64 id) {
    ASSERT(ev != NULL && name != NULL);
    const usize len = strlen(name);
    if (len == 0 || len > EVENTS_NAME_MAX) return NULL;
    /* A record must fit an empty ring even after the wrap, or a registered
       type could be permanently unpostable. */
    if (EV_REC_HDR + size > ev->cfg.ring_cap) return NULL;
    const u64 real_id = use_id ? id : hash_bytes(name, len);
    return ev_register_impl(ev, name, len, size, real_id);
}

EventType* event_register(Events* ev, const char* name, usize size) {
    return ev_register(ev, name, size, 0, 0);
}

EventType* event_register_dbg(Events* ev, const char* name, usize size, u64 id) {
    return ev_register(ev, name, size, 1, id);
}

/* ---- subscriptions ---- */

b32 event_subscribe(Events* ev, EventType* t, EventFn fn, void* user, OwnerId owner) {
    ASSERT(ev != NULL && t != NULL && fn != NULL);
    ASSERT(t->bus == ev);
    ASSERT(owner != EVENTS_OWNER_NONE);
    /* A subscription that appeared mid-delivery would receive an event it
       never saw begin; the next frame is soon enough. */
    ASSERT(ev->delivering == 0);
    /* Release: the assert above is the only reader, and a release build has
       no delivery-in-progress flag to read. */
    UNUSED(ev);

    for (u32 i = 0; i < t->sub_count; ++i) {
        if (!t->subs[i].active) {
            t->subs[i].fn = fn;
            t->subs[i].user = user;
            t->subs[i].owner = owner;
            t->subs[i].active = 1;
            return 1;
        }
    }
    if (t->sub_count >= EVENTS_MAX_SUBS) return 0;
    EventSub* s = &t->subs[t->sub_count++];
    s->fn = fn;
    s->user = user;
    s->owner = owner;
    s->active = 1;
    return 1;
}

static void ev_unsubscribe_type(EventType* t, OwnerId owner) {
    for (u32 i = 0; i < t->sub_count; ++i) {
        if (t->subs[i].active && t->subs[i].owner == owner) t->subs[i].active = 0;
    }
}

void event_unsubscribe_owner(Events* ev, OwnerId owner) {
    ASSERT(ev != NULL);
    if (owner == EVENTS_OWNER_NONE) return;
    for (u32 i = 0; i < ev->type_count; ++i) ev_unsubscribe_type(ev_type_at(ev, i), owner);
}

/* ---- delivery ---- */

/* The one place a handler runs. `delivered` counts every record that reached
   here, subscriber or not, which is what keeps posted == delivered + dropped
   checkable after a flush. A handler may unsubscribe (its own owner included)
   and post; a subscription added here is refused by the assert above. The copy
   of the slot is taken before the call, so a handler that deactivates its own
   slot does not lose the call it is in. */
static void ev_deliver(Events* ev, EventType* t, void* payload) {
    ++ev->delivered;
    if (t->sub_count == 0) return;
    ++ev->delivering;
    for (u32 i = 0; i < t->sub_count; ++i) {
        const EventSub s = t->subs[i];
        if (!s.active) continue;
        s.fn(ev->main_ctx, t, payload, s.user);
    }
    --ev->delivering;
}

void event_post(ThreadCtx* ctx, EventType* t, const void* payload) {
    ASSERT(ctx != NULL && t != NULL);
    ASSERT(t->size == 0 || payload != NULL);
    EvRing* r = ctx->ev;
    ASSERT(r != NULL && r->bus == t->bus); /* a context the bus never attached */

    const usize size = t->size;
    const u64 len = EV_REC_HDR + (u64)size;
    const u64 w = __atomic_load_n(&r->write, __ATOMIC_RELAXED);
    const u64 rd = __atomic_load_n(&r->read, __ATOMIC_ACQUIRE);
    if (w - rd + len > r->cap) {
        /* Dropped, not overwritten: the flusher may be reading the oldest
           record right now, and a blocking post would stall a worker. */
        __atomic_fetch_add(&r->bus->dropped, 1, __ATOMIC_RELAXED);
        return;
    }
    const u32 hdr[2] = { t->type_slot, (u32)size };
    ev_ring_put(r, w, hdr, EV_REC_HDR);
    if (size != 0) ev_ring_put(r, w + EV_REC_HDR, payload, size);
    /* Release: the header and payload stores above happen before the flusher's
       acquire load of `write` sees this record. */
    __atomic_store_n(&r->write, w + len, __ATOMIC_RELEASE);
    __atomic_fetch_add(&r->bus->posted, 1, __ATOMIC_RELAXED);
}

void event_post_immediate(Events* ev, ThreadCtx* ctx, EventType* t, const void* payload) {
    ASSERT(ev != NULL && ctx != NULL && t != NULL);
    ASSERT(ev->main_ctx != NULL);
    ASSERT(t->bus == ev);
    ASSERT(platform_thread_id() == ev->main_tid); /* immediate is the frame thread's */
    ASSERT(t->size == 0 || payload != NULL);
    /* Delivery takes the frame context from the bus, not from the caller; ctx
       is checked above so a wrong one is caught in dev, and carries nothing
       in release. */
    UNUSED(ctx);
    __atomic_fetch_add(&ev->posted, 1, __ATOMIC_RELAXED);
    /* No copy: the caller's memory is valid for the call, which is the whole
       lifetime an immediate delivery has. */
    ev_deliver(ev, t, (void*)payload);
}

static void ev_drain(Events* ev, EvRing* r) {
    const u64 rd0 = __atomic_load_n(&r->read, __ATOMIC_RELAXED);
    const u64 wr = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
    u64 rd = rd0;
    while (rd < wr) {
        u32 hdr[2];
        ev_ring_get(r, rd, hdr, EV_REC_HDR);
        const u32 slot = hdr[0];
        const usize size = hdr[1];
        ASSERT(slot < ev->type_count);
        EventType* t = ev_type_at(ev, slot);
        ASSERT(t->type_slot == slot && t->size == size); /* a torn or stale record */

        void* payload = NULL;
        if (size != 0) {
            payload = arena_alloc(&ev->stage, size, 8);
            if (payload == NULL) {
                /* The staging reserve could not grow; drop rather than hand a
                   handler a pointer into a record that may wrap. */
                __atomic_fetch_add(&ev->dropped, 1, __ATOMIC_RELAXED);
                rd += EV_REC_HDR + size;
                continue;
            }
            ev_ring_get(r, rd + EV_REC_HDR, payload, size);
        }
        rd += EV_REC_HDR + size;
        ev_deliver(ev, t, payload);
    }
    /* Publish progress once per ring: release so a writer's acquire load of
       read sees the space free only after the payloads above were consumed. */
    __atomic_store_n(&r->read, wr, __ATOMIC_RELEASE);
}

void event_flush(Events* ev) {
    ASSERT(ev != NULL && ev->main_ctx != NULL);
    ASSERT(platform_thread_id() == ev->main_tid);
    ASSERT(ev->flushing == 0);
    ev->flushing = 1;
    /* Last flush's payloads are dead by now (their handlers returned); a
       handler that keeps a pointer past its call breaks the contract. */
    arena_reset(&ev->stage, 0);
    /* Every ring with unread records is drained, attached or not: a worker
       that detached with records still in its ring left work that the frame
       it posted in is owed (events_detach says so). An unattached ring's
       `write` is stable, so the acquire load is the whole check. */
    for (u32 i = 0; i < ev->cfg.max_threads; ++i) {
        EvRing* r = &ev->rings[i];
        if (__atomic_load_n(&r->write, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&r->read, __ATOMIC_ACQUIRE)) {
            ev_drain(ev, r);
        }
    }
    ev->flushing = 0;
}

void event_stats(const Events* ev, EventStats* out) {
    ASSERT(ev != NULL && out != NULL);
    u32 subs = 0;
    for (u32 i = 0; i < ev->type_count; ++i) {
        for (u32 s = 0; s < ev->types[i].sub_count; ++s) {
            if (ev->types[i].subs[s].active) ++subs;
        }
    }
    u32 rings = 0;
    for (u32 i = 0; i < ev->cfg.max_threads; ++i) {
        if (ev->rings[i].claimed != 0) ++rings;
    }
    out->posted = __atomic_load_n(&ev->posted, __ATOMIC_RELAXED);
    out->delivered = ev->delivered;
    out->dropped = __atomic_load_n(&ev->dropped, __ATOMIC_RELAXED);
    out->types = ev->type_count;
    out->subs = subs;
    out->rings = rings;
}
