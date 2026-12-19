#include "core/profiler.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "base/assert.h"
#include "base/hash.h"
#include "base/mem.h"
#include "base/str.h"
#include "platform/platform.h"

/* Records and rings are compiled in every configuration: interning, the
   collector and the export stay usable, and a disabled build only turns the
   recording path into the header's no-ops.

   The ring is single-producer/single-consumer. The writer owns `write` and
   publishes each record with a release store; the collector owns `read` and
   publishes its progress with a release store the writer loads before making
   room. Neither side needs a read-modify-write for the ring itself: no lock
   and no CAS on the recording path. A full ring drops the record and counts
   it — overwriting would race the collector's reads. */

typedef struct ProfStatsSlot {
    u64 records;   /* parsed by the collector */
    u64 unmatched;
} ProfStatsSlot;

/* A 16-byte record. Kind and zone share one word with arg; zone ids only
   grow, so parse order is begin before use. */
enum {
    KIND_NONE = 0,
    KIND_BEGIN = 1,
    KIND_END = 2,
    KIND_MARK = 3, /* written by prof_frame_mark */
};

#define REC_ZONE_MASK 0xFFFFull
#define REC_KIND_SHIFT 16
#define REC_KIND_MASK 0xFFull
#define REC_ARG_SHIFT 24

typedef struct Rec {
    u64 a; /* zone | kind << 16 | arg << 24 */
    u64 b; /* platform_ticks at the event */
} Rec;

STATIC_ASSERT(sizeof(Rec) == 16, "a record is 16 bytes");

typedef struct ProfSpan {
    u64 t_begin;
    u64 t_end;
    u32 arg;
    u16 zone;
    u16 thread; /* ring index */
} ProfSpan;

STATIC_ASSERT(sizeof(ProfSpan) == 24, "a span is 24 bytes");

struct ProfRing {
    Rec* recs;
    u32  cap; /* power of two */
    u32  mask;
    u64  write;   /* atomic: release by the writer, acquire by the collector */
    u64  read;    /* atomic: release by the collector, acquire by the writer */
    u64  dropped; /* atomic add by the writer, relaxed load by the collector */
    b32  claimed; /* atomic CAS in prof_attach */
};

/* Collector-side state for one ring. Kept apart from ProfRing so the writer
   never touches a line the collector writes. */
typedef struct RingCollect {
    struct {
        u64 t_begin;
        u32 arg;
        u16 zone;
        u16 open; /* 1: a span; 0: an unused entry (kept for release) */
    } open[PROF_STACK_DEPTH];
    u32 depth; /* total open spans, including ones past PROF_STACK_DEPTH */
    u64 last_mark; /* ticks of the newest barrier mark seen this frame */
} RingCollect;

/* One frame's spans, recycled by frame % flight_frames. frame/count/t_first/
   t_last are accessed atomically so a crash dump on another thread sees a
   consistent snapshot of what the collector has published. */
typedef struct SpanSlot {
    u32      frame; /* 0 = never used (frame numbers start at 1) */
    u32      count;
    u64      t_first; /* earliest begin */
    u64      t_last;  /* latest end or barrier mark */
    ProfSpan store[];
} SpanSlot;

struct Profiler {
    Allocator*     alloc;
    ProfConfig     cfg;
    ProfStatsSlot  stats;

    ProfRing*      rings;      /* cfg.max_threads */
    RingCollect*   collect;    /* cfg.max_threads */
    SpanSlot**     slots;      /* cfg.flight_frames */
    usize*         slot_bytes; /* allocation size per slot, for the free */

    u64 ticks_per_sec; /* measured at init: the tick/ns pair the trace needs */
    u64 tsc_base;
    u64 ns_base;

    /* zone table: open addressing, id = slot + 1, ids grow and are never reused */
    u32*        zone_hash; /* full hash; meaningful only where zone_id != 0 */
    u16*        zone_id;   /* 0 = empty slot */
    u32*        slot_of_id; /* id -> table slot */
    char (*names)[PROF_NAME_MAX + 1];
    u32         zone_count;
    u32         zone_mask;

    u32 collecting_frame;
};

/* ---- configuration ---- */

ProfConfig prof_config_default(void) {
    ProfConfig c;
    c.ring_cap = 2048;
    c.flight_frames = 128;
    c.spans_per_frame = 4096;
    c.max_threads = 64;
    c.max_zones = 1024;
    return c;
}

/* Smallest power of two >= v, capped so the doubling cannot overflow u32.
   max_zones <= PROF_ZONE_MAX (0xFFFE), so v <= 0x1FFFC and 2^18 covers it. */
static u32 prof_next_pow2(u64 v) {
    u32 p = 8;
    while (p < v) p <<= 1;
    return p;
}

/* Busy-waits 2 ms against the wall clock. platform_ticks is the invariant TSC
   on such a machine and the same clock as time_ns elsewhere; either way the
   pair is what converts a trace to wall time, and a reader can check it. */
static void prof_measure_ticks(Profiler* p) {
    const u64 t0 = platform_ticks();
    const u64 n0 = platform_time_ns();
    const u64 want = n0 + 2000000ull;
    u64 n1 = n0;
    while (n1 < want) n1 = platform_time_ns();
    const u64 t1 = platform_ticks();

    p->tsc_base = t0;
    p->ns_base = n0;
    p->ticks_per_sec = 1000000000ull;
    if (t1 > t0 && n1 > n0) {
        const u64 rate = mul_div_u64(t1 - t0, 1000000000ull, n1 - n0);
        if (rate != 0) p->ticks_per_sec = rate;
    }
}

/* ---- lifetime ---- */

static b32 prof_alloc_tables(Profiler* p) {
    Allocator* a = p->alloc;
    const ProfConfig* c = &p->cfg;

    p->rings = (ProfRing*)mem_alloc(a, sizeof(ProfRing) * c->max_threads, 16);
    p->collect = (RingCollect*)mem_alloc(a, sizeof(RingCollect) * c->max_threads, 16);
    p->slots = (SpanSlot**)mem_alloc(a, sizeof(SpanSlot*) * c->flight_frames, 16);
    p->slot_bytes = (usize*)mem_alloc(a, sizeof(usize) * c->flight_frames, 16);
    p->zone_mask = prof_next_pow2((u64)c->max_zones * 2) - 1;
    /* The hash table is sized to the mask; zone_hash/zone_id/names are all
       indexed by a table slot, so they all get mask+1 entries. slot_of_id is
       indexed by an id (1..max_zones), so it needs max_zones+1. */
    p->zone_hash = (u32*)mem_alloc(a, (usize)sizeof(u32) * (p->zone_mask + 1), 16);
    p->zone_id = (u16*)mem_alloc(a, (usize)sizeof(u16) * (p->zone_mask + 1), 2);
    p->slot_of_id = (u32*)mem_alloc(a, (usize)sizeof(u32) * (c->max_zones + 1), 4);
    p->names = (char (*)[PROF_NAME_MAX + 1])mem_alloc(
        a, (usize)sizeof(char) * (PROF_NAME_MAX + 1) * (p->zone_mask + 1), 1);
    if (p->rings == NULL || p->collect == NULL || p->slots == NULL || p->slot_bytes == NULL ||
        p->zone_hash == NULL || p->zone_id == NULL || p->slot_of_id == NULL || p->names == NULL) {
        return 0;
    }
    mem_zero(p->rings, sizeof(ProfRing) * c->max_threads);
    mem_zero(p->collect, sizeof(RingCollect) * c->max_threads);
    mem_zero(p->slots, sizeof(SpanSlot*) * c->flight_frames);
    mem_zero(p->slot_bytes, sizeof(usize) * c->flight_frames);
    mem_zero(p->zone_hash, (usize)sizeof(u32) * (p->zone_mask + 1));
    mem_zero(p->zone_id, (usize)sizeof(u16) * (p->zone_mask + 1));

    for (u32 i = 0; i < c->max_threads; ++i) {
        p->rings[i].cap = c->ring_cap;
        p->rings[i].mask = c->ring_cap - 1;
        p->rings[i].recs = (Rec*)mem_alloc(a, (usize)c->ring_cap * sizeof(Rec), 16);
        if (p->rings[i].recs == NULL) return 0;
    }
    return 1;
}

static void prof_free_tables(Profiler* p) {
    Allocator* a = p->alloc;
    const ProfConfig* c = &p->cfg;

    if (p->rings != NULL) {
        for (u32 i = 0; i < c->max_threads; ++i) {
            if (p->rings[i].recs != NULL)
                mem_free(a, p->rings[i].recs, (usize)c->ring_cap * sizeof(Rec), 16);
        }
        mem_free(a, p->rings, sizeof(ProfRing) * c->max_threads, 16);
    }
    if (p->collect != NULL) mem_free(a, p->collect, sizeof(RingCollect) * c->max_threads, 16);
    if (p->slots != NULL && p->slot_bytes != NULL) {
        for (u32 i = 0; i < c->flight_frames; ++i) {
            if (p->slots[i] != NULL) mem_free(a, p->slots[i], p->slot_bytes[i], 16);
        }
    }
    if (p->slots != NULL) mem_free(a, p->slots, sizeof(SpanSlot*) * c->flight_frames, 16);
    if (p->slot_bytes != NULL) mem_free(a, p->slot_bytes, sizeof(usize) * c->flight_frames, 16);
    if (p->zone_hash != NULL) mem_free(a, p->zone_hash, (usize)sizeof(u32) * (p->zone_mask + 1), 16);
    if (p->zone_id != NULL) mem_free(a, p->zone_id, (usize)sizeof(u16) * (p->zone_mask + 1), 2);
    if (p->slot_of_id != NULL) mem_free(a, p->slot_of_id, (usize)sizeof(u32) * (c->max_zones + 1), 4);
    if (p->names != NULL) {
        mem_free(a, p->names, (usize)sizeof(char) * (PROF_NAME_MAX + 1) * (p->zone_mask + 1), 1);
    }
}

Profiler* prof_init(Allocator* a, const ProfConfig* cfg) {
    ASSERT(a != NULL);
    ProfConfig def;
    if (cfg == NULL) {
        def = prof_config_default();
        cfg = &def;
    }
    const ProfConfig* c = cfg;
    ASSERT(mem_is_pow2(c->ring_cap));
    ASSERT(c->flight_frames != 0 && c->spans_per_frame != 0 && c->max_threads != 0);
    ASSERT(c->max_zones != 0 && c->max_zones <= PROF_ZONE_MAX);
    if (!mem_is_pow2(c->ring_cap) || c->flight_frames == 0 || c->spans_per_frame == 0 ||
        c->max_threads == 0 || c->max_threads > 0xFFFFu || c->max_zones == 0 ||
        c->max_zones > PROF_ZONE_MAX || c->ring_cap > (1u << 20) ||
        c->spans_per_frame > (1u << 20) || c->flight_frames > (1u << 20)) {
        return NULL;
    }
    Profiler* p = (Profiler*)mem_alloc(a, sizeof(Profiler), 16);
    if (p == NULL) return NULL;
    mem_zero(p, sizeof *p);
    p->alloc = a;
    p->cfg = *c;

    if (!prof_alloc_tables(p)) {
        prof_free_tables(p);
        mem_free(a, p, sizeof *p, 16);
        return NULL;
    }
    prof_measure_ticks(p);
    return p;
}

void prof_shutdown(Profiler* p) {
    if (p == NULL) return;
    for (u32 i = 0; i < p->cfg.max_threads; ++i) {
        const ProfRing* r = &p->rings[i];
        /* A live writer would store through a freed ring, and a record still
           in the ring would be lost silently. Drain or collect first. */
        VERIFY(__atomic_load_n(&r->claimed, __ATOMIC_ACQUIRE) == 0);
        VERIFY(__atomic_load_n(&r->write, __ATOMIC_ACQUIRE) ==
               __atomic_load_n(&r->read, __ATOMIC_ACQUIRE));
    }
    Allocator* a = p->alloc;
    prof_free_tables(p);
    mem_free(a, p, sizeof *p, 16);
}

/* ---- rings ---- */

b32 prof_attach(Profiler* p, ThreadCtx* ctx) {
    ASSERT(p != NULL && ctx != NULL);
    if (ctx->prof != NULL) return 0; /* one ring per context */
    for (u32 i = 0; i < p->cfg.max_threads; ++i) {
        b32 expected = 0;
        if (__atomic_compare_exchange_n(&p->rings[i].claimed, &expected, 1, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            /* Attach does not touch the ring's cursor: a detached ring can
               still hold records the next collect has to see (its owner
               left without one), and rewinding the writable window under a
               live consumer would lose them. A ring picked at max_threads
               with pending records means the host reconfigured without a
               drain; the assertion names that bug. The kept span stack
               belongs to those records and is never reset here. */
            ASSERT(__atomic_load_n(&p->rings[i].write, __ATOMIC_ACQUIRE) ==
                   __atomic_load_n(&p->rings[i].read, __ATOMIC_ACQUIRE));
            ctx->prof = &p->rings[i];
            return 1;
        }
    }
    return 0;
}

/* ---- the recording path ---- */

#if PROF_ENABLED

static void prof_record(ThreadCtx* ctx, u32 kind, ProfZoneId zone, u32 arg) {
    ProfRing* r = ctx->prof;
    if (r == NULL) return; /* an unprofiled thread records nothing */
    const u64 w = __atomic_load_n(&r->write, __ATOMIC_RELAXED);
    const u64 rd = __atomic_load_n(&r->read, __ATOMIC_ACQUIRE);
    if (w - rd >= r->cap) {
        __atomic_fetch_add(&r->dropped, 1, __ATOMIC_RELAXED);
        return;
    }
    Rec rec;
    rec.a = (u64)zone | ((u64)kind << REC_KIND_SHIFT) | ((u64)arg << REC_ARG_SHIFT);
    rec.b = platform_ticks();
    mem_copy(&r->recs[w & r->mask], &rec, sizeof rec);
    __atomic_store_n(&r->write, w + 1, __ATOMIC_RELEASE);
}

void prof_begin(ThreadCtx* ctx, ProfZoneId id, u32 arg) {
    ASSERT(ctx != NULL);
    if (id == PROF_ZONE_NONE) return;
    prof_record(ctx, KIND_BEGIN, id, arg);
}

void prof_end(ThreadCtx* ctx) {
    ASSERT(ctx != NULL);
    prof_record(ctx, KIND_END, 0, 0);
}

ProfScope prof_scope_open(ThreadCtx* ctx, ProfZoneId id) {
    ProfScope s;
    s.ctx = ctx;
    s.recorded = 0;
    if (ctx != NULL && id != PROF_ZONE_NONE) {
        prof_begin(ctx, id, 0);
        s.recorded = 1;
    }
    return s;
}

void prof_scope_close(ProfScope* s) {
    if (s->recorded) prof_end(s->ctx);
    s->recorded = 0;
}

#endif

/* Recording off: nothing to close, so no mark is written and the collector
   keeps no empty frames (zero cost means zero records). */
void prof_frame_mark(ThreadCtx* ctx) {
    ASSERT(ctx != NULL);
#if PROF_ENABLED
    prof_record(ctx, KIND_MARK, PROF_ZONE_NONE, 0);
#else
    (void)ctx;
#endif
}

/* ---- zone registry ---- */

/* Truncate a UTF-8 name at PROF_NAME_MAX without splitting a codepoint; a
   partially cut sequence would make the JSON trace invalid. */
static usize prof_name_len(const char* ptr, usize len) {
    if (len <= PROF_NAME_MAX) return len;
    usize cut = PROF_NAME_MAX;
    while (cut > 0 && ((u8)ptr[cut] & 0xC0) == 0x80) --cut;
    return cut;
}

/* The full hash is stored and occupancy is zone_id[i] != 0. Equal hashes are
   still compared by name, so two distinct strings never alias to one id. */
ProfZoneId prof_zone_id(Profiler* p, const char* name) {
    ASSERT(p != NULL);
    if (name == NULL) return PROF_ZONE_NONE;
    Str s = str_from_cstr(name);
    s.len = prof_name_len(s.ptr, s.len);
    const u32 h = (u32)hash_bytes(s.ptr, s.len);

    u32 slot = (u32)((h * 0x9E3779B1u) >> 8) & p->zone_mask;
    for (;;) {
        if (p->zone_id[slot] == 0) break;
        if (p->zone_hash[slot] == h && p->names[slot][s.len] == '\0' &&
            (s.len == 0 || memcmp(p->names[slot], s.ptr, s.len) == 0)) {
            return p->zone_id[slot];
        }
        slot = (slot + 1) & p->zone_mask;
    }
    if (p->zone_count >= p->cfg.max_zones) return PROF_ZONE_NONE;

    const ProfZoneId id = (ProfZoneId)(p->zone_count + 1); /* 0 is NONE */
    p->zone_hash[slot] = h;
    p->zone_id[slot] = id;
    p->slot_of_id[id] = slot;
    mem_set(p->names[slot], 0, PROF_NAME_MAX + 1);
    if (s.len != 0) mem_copy(p->names[slot], s.ptr, s.len);
    ++p->zone_count;
    return id;
}

const char* prof_zone_name(const Profiler* p, ProfZoneId id) {
    static const char k_empty[] = "";
    if (p == NULL || id == PROF_ZONE_NONE || id > p->zone_count) return k_empty;
    return p->names[p->slot_of_id[id]];
}

/* ---- collector ----
   One pass over every ring in ring order, so a collection is deterministic.
   Spans land in the slot of the frame being collected. A begin still open
   when the ring ends is closed at the newest timestamp the ring holds (mark
   and records compared), never before its own begin: the work it timed was
   joined before the collector ran, so the span has a defensible end. */

static SpanSlot* span_slot_ensure(Profiler* p, u32 frame) {
    const u32 idx = frame % p->cfg.flight_frames;
    SpanSlot* s = p->slots[idx];
    if (s == NULL) {
        /* Allocated on first use and recycled from then on: a shallow profile
           never pays for a deep frame's slots. The size is recorded so the
           shutdown can free it without recomputing the config. All fields are
           initialised before the pointer is published for crash readers. */
        const usize bytes = sizeof(SpanSlot) + (usize)p->cfg.spans_per_frame * sizeof(ProfSpan);
        s = (SpanSlot*)mem_alloc(p->alloc, bytes, 16);
        if (s == NULL) return NULL;
        __atomic_store_n(&s->frame, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s->count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s->t_first, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s->t_last, 0, __ATOMIC_RELAXED);
        p->slot_bytes[idx] = bytes;
        __atomic_store_n(&p->slots[idx], s, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&s->frame, __ATOMIC_RELAXED) != frame) {
        __atomic_store_n(&s->count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s->t_first, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s->t_last, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s->frame, frame, __ATOMIC_RELEASE);
    }
    return s;
}

static void span_push(SpanSlot* s, const ProfConfig* c, ProfStatsSlot* st, u16 thread,
                      ProfZoneId zone, u32 arg, u64 t0, u64 t1) {
    if (s == NULL) {
        ++st->unmatched;
        return;
    }
    const u32 count = __atomic_load_n(&s->count, __ATOMIC_RELAXED);
    if (count >= c->spans_per_frame) {
        ++st->unmatched; /* counted, not stored */
        return;
    }
    ProfSpan* sp = &s->store[count];
    sp->t_begin = t0;
    sp->t_end = t1;
    sp->arg = arg;
    sp->zone = zone;
    sp->thread = thread;
    /* Release publishes the span before the crash dump can see the new count. */
    __atomic_store_n(&s->count, count + 1, __ATOMIC_RELEASE);
    const u64 tf = __atomic_load_n(&s->t_first, __ATOMIC_RELAXED);
    if (tf == 0 || t0 < tf) __atomic_store_n(&s->t_first, t0, __ATOMIC_RELAXED);
    if (t1 > __atomic_load_n(&s->t_last, __ATOMIC_RELAXED)) {
        __atomic_store_n(&s->t_last, t1, __ATOMIC_RELAXED);
    }
}

/* Closes the innermost open entry at t. Entries past PROF_STACK_DEPTH are not
   stored, so the first PROF_STACK_DEPTH spans keep their real zone and time. */
static void ring_close_top(Profiler* p, SpanSlot* slot, u32 ring, u64 t) {
    RingCollect* c = &p->collect[ring];
    if (c->depth == 0) {
        ++p->stats.unmatched;
        return;
    }
    --c->depth;
    if (c->depth >= PROF_STACK_DEPTH) return;
    if (c->open[c->depth].open == 0) return;
    span_push(slot, &p->cfg, &p->stats, (u16)ring, (ProfZoneId)c->open[c->depth].zone,
              c->open[c->depth].arg, c->open[c->depth].t_begin, t);
}

static void collect_ring(Profiler* p, u32 ring, SpanSlot* slot) {
    ProfRing* r = &p->rings[ring];
    RingCollect* c = &p->collect[ring];

    const u64 rd = __atomic_load_n(&r->read, __ATOMIC_RELAXED);
    const u64 wr = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
    u64 newest = 0;
    c->last_mark = 0; /* marks seen this frame only */

    for (u64 seq = rd; seq < wr; ++seq) {
        Rec rec;
        mem_copy(&rec, &r->recs[seq & r->mask], sizeof rec); /* whole record, then parse */
        const u32 kind = (u32)((rec.a >> REC_KIND_SHIFT) & REC_KIND_MASK);
        const u16 zone = (u16)(rec.a & REC_ZONE_MASK);
        const u32 arg = (u32)(rec.a >> REC_ARG_SHIFT);
        ++p->stats.records;
        newest = rec.b;

        switch (kind) {
        case KIND_BEGIN:
            if (c->depth < PROF_STACK_DEPTH) {
                c->open[c->depth].t_begin = rec.b;
                c->open[c->depth].arg = arg;
                c->open[c->depth].zone = zone;
                c->open[c->depth].open = 1;
            } else {
                ++p->stats.unmatched; /* too deep to store; depth still counts it */
            }
            ++c->depth;
            break;
        case KIND_END:
            ring_close_top(p, slot, ring, rec.b);
            break;
        case KIND_MARK:
            c->last_mark = rec.b;
            break;
        default:
            break; /* a kind this build does not know: skipped */
        }
    }
    /* Publish progress: everything up to wr has been read. */
    __atomic_store_n(&r->read, wr, __ATOMIC_RELEASE);

    if (c->depth == 0) {
        /* Nothing left open. A frame that recorded only a mark still needs a
           bracket time, so its span carries the mark rather than zero. */
        if (slot != NULL && c->last_mark != 0 &&
            __atomic_load_n(&slot->t_first, __ATOMIC_RELAXED) == 0) {
            __atomic_store_n(&slot->t_first, c->last_mark, __ATOMIC_RELAXED);
            __atomic_store_n(&slot->t_last, c->last_mark, __ATOMIC_RELAXED);
        }
        return;
    }
    /* The end is the newest timestamp on the ring, never older than the open
       begin: an end before a begin would invert the span. With no records at
       all the begin's own time stands in. */
    u64 t_end = newest;
    if (c->last_mark > t_end) t_end = c->last_mark;
    if (t_end == 0) {
        const u32 top = c->depth < PROF_STACK_DEPTH ? c->depth - 1 : PROF_STACK_DEPTH - 1;
        t_end = c->open[top].t_begin;
    }
    while (c->depth > 0) ring_close_top(p, slot, ring, t_end);
}

void prof_detach(Profiler* p, ThreadCtx* ctx) {
    ASSERT(p != NULL && ctx != NULL);
    ASSERT(ctx->prof == NULL || (p->rings <= ctx->prof && ctx->prof < p->rings + p->cfg.max_threads));
    if (ctx->prof == NULL) return;
    if (p->rings <= ctx->prof && ctx->prof < p->rings + p->cfg.max_threads) {
        const u32 ring = (u32)(ctx->prof - p->rings);
        /* Drain before releasing, so a thread that exits does not lose its
           tail; the caller owns the thread (joined, or the thread itself on
           exit), so this read does not race it. With no frame collected yet
           there is nowhere to file the spans: they stay in the ring and the
           first collect takes them, which is why a ring is never rewound on
           attach. */
        if (p->collecting_frame != 0) {
            SpanSlot* slot = span_slot_ensure(p, p->collecting_frame);
            collect_ring(p, ring, slot);
            p->collect[ring].depth = 0; /* the stack belonged to those records */
        }
        __atomic_store_n(&p->rings[ring].claimed, 0, __ATOMIC_RELEASE);
    }
    ctx->prof = NULL;
}

void prof_collect(Profiler* p, u32 frame) {
    ASSERT(p != NULL);
    ASSERT(frame != 0); /* frame 0 marks an unused recorder slot */
    p->collecting_frame = frame;

    /* Allocate the frame's slot only when a ring actually has records: a
       frame in which nothing was profiled costs no allocation and leaves no
       empty slot behind. */
    b32 any = 0;
    for (u32 i = 0; i < p->cfg.max_threads && !any; ++i) {
        if (__atomic_load_n(&p->rings[i].write, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&p->rings[i].read, __ATOMIC_ACQUIRE)) {
            any = 1;
        }
    }
    if (!any) return;

    SpanSlot* slot = span_slot_ensure(p, frame);
    for (u32 i = 0; i < p->cfg.max_threads; ++i) {
        /* Every ring is scanned: a detached ring can still hold records of
           the frame that just ended (its owner left without a collect). The
           acquire pairs with the release store inside prof_attach's claim. */
        collect_ring(p, i, slot);
    }
}

void prof_stats(const Profiler* p, ProfStats* out) {
    ASSERT(p != NULL && out != NULL);
    out->records = p->stats.records;
    out->unmatched = p->stats.unmatched;
    out->dropped = 0;
    out->zones = p->zone_count;
    out->threads = 0;
    out->frames_kept = 0;
    for (u32 i = 0; i < p->cfg.max_threads; ++i) {
        if (__atomic_load_n(&p->rings[i].claimed, __ATOMIC_RELAXED) != 0) ++out->threads;
        out->dropped += __atomic_load_n(&p->rings[i].dropped, __ATOMIC_RELAXED);
    }
    for (u32 i = 0; i < p->cfg.flight_frames; ++i) {
        SpanSlot* s = __atomic_load_n(&p->slots[i], __ATOMIC_ACQUIRE);
        if (s != NULL && __atomic_load_n(&s->frame, __ATOMIC_ACQUIRE) != 0) ++out->frames_kept;
    }
}

/* ---- trace export ----
   Two passes over the same writer: a dry run measures the exact size, then the
   buffer is allocated once and the writer fills it with no spare capacity. */

typedef struct TraceBuf {
    Allocator* alloc;
    char*      ptr;
    usize      len;
    usize      cap;
    b32        dry;
    b32        failed;
    b32        need_comma; /* a trace event was already written */
} TraceBuf;

static void tb_put(TraceBuf* b, const char* s, usize n) {
    if (b->failed) return;
    if (b->len > (usize)-1 - n) {
        b->failed = 1;
        return;
    }
    if (b->dry) {
        b->len += n;
        return;
    }
    if (b->len + n > b->cap) {
        b->failed = 1;
        return;
    }
    mem_copy(b->ptr + b->len, s, n);
    b->len += n;
}

static void tb_str(TraceBuf* b, const char* s) {
    usize n = 0;
    while (s[n] != '\0') ++n;
    tb_put(b, s, n);
}

static void tb_u64(TraceBuf* b, u64 v) {
    char tmp[32];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v != 0);
    char out[32];
    for (int i = 0; i < n; ++i) out[i] = tmp[n - 1 - i];
    tb_put(b, out, (usize)n);
}

/* JSON string with the escapes the format requires: a zone name is host
   memory but may still hold a quote or a control byte. */
static void tb_json_str(TraceBuf* b, const char* s) {
    static const char k_hex[] = "0123456789abcdef";
    tb_put(b, "\"", 1);
    for (const unsigned char* p = (const unsigned char*)s; *p != '\0'; ++p) {
        switch (*p) {
        case '"': tb_put(b, "\\\"", 2); break;
        case '\\': tb_put(b, "\\\\", 2); break;
        case '\n': tb_put(b, "\\n", 2); break;
        case '\r': tb_put(b, "\\r", 2); break;
        case '\t': tb_put(b, "\\t", 2); break;
        default:
            if (*p < 0x20) {
                char esc[6] = { '\\', 'u', '0', '0', k_hex[*p >> 4], k_hex[*p & 0xF] };
                tb_put(b, esc, 6);
            } else {
                tb_put(b, (const char*)p, 1);
            }
            break;
        }
    }
    tb_put(b, "\"", 1);
}

/* Chrome Trace timestamps are microseconds since the tick/ns pair taken at
   init; that pair is also what a reader needs to check a TSC/clock drift. */
static u64 trace_us(const Profiler* p, u64 ticks) {
    if (ticks <= p->tsc_base) return p->ns_base / 1000ull;
    return p->ns_base / 1000ull + mul_div_u64(ticks - p->tsc_base, 1000000ull, p->ticks_per_sec);
}

static void tb_event_begin(TraceBuf* b) {
    if (b->need_comma) tb_put(b, ",", 1);
    b->need_comma = 1;
}

static void tb_span(TraceBuf* b, const Profiler* p, const ProfSpan* sp) {
    const u64 t0 = trace_us(p, sp->t_begin);
    const u64 t1 = trace_us(p, sp->t_end > sp->t_begin ? sp->t_end : sp->t_begin);
    tb_event_begin(b);
    tb_str(b, "{\"name\":");
    tb_json_str(b, prof_zone_name(p, (ProfZoneId)sp->zone));
    tb_str(b, ",\"ph\":\"X\",\"ts\":");
    tb_u64(b, t0);
    tb_str(b, ",\"dur\":");
    tb_u64(b, t1 - t0);
    tb_str(b, ",\"tid\":");
    tb_u64(b, (u64)sp->thread + 1);
    tb_str(b, ",\"args\":{\"arg\":");
    tb_u64(b, sp->arg);
    tb_str(b, "}}");
}

/* ph "B" or "E" around a frame's spans; a frame with no spans still gets
   brackets, so a gap in the timeline means the slot was recycled. */
static void tb_frame_mark(TraceBuf* b, const Profiler* p, const char* ph, u32 frame, u64 ticks) {
    tb_event_begin(b);
    tb_str(b, "{\"name\":\"frame ");
    tb_u64(b, frame);
    tb_str(b, "\",\"ph\":\"");
    tb_str(b, ph);
    tb_str(b, "\",\"cat\":\"frame\",\"pid\":0,\"tid\":0,\"ts\":");
    tb_u64(b, trace_us(p, ticks));
    tb_str(b, "}");
}

static void trace_render(TraceBuf* b, const Profiler* p) {
    tb_str(b, "{\"displayTimeUnit\":\"ms\",\"profiler\":{\"ticks_per_sec\":");
    tb_u64(b, p->ticks_per_sec);
    tb_str(b, ",\"ticks_base\":");
    tb_u64(b, p->tsc_base);
    tb_str(b, ",\"ns_base\":");
    tb_u64(b, p->ns_base);
    tb_str(b, "},\"traceEvents\":[");

    /* One track per attached ring, so a thread's spans do not pile onto the
       frame track. */
    for (u32 i = 0; i < p->cfg.max_threads; ++i) {
        if (__atomic_load_n(&p->rings[i].claimed, __ATOMIC_RELAXED) == 0) continue;
        tb_event_begin(b);
        tb_str(b, "{\"name\":\"thread ");
        tb_u64(b, i);
        tb_str(b, "\",\"ph\":\"M\",\"pid\":1,\"tid\":");
        tb_u64(b, (u64)i + 1);
        tb_str(b, ",\"cat\":\"thread_name\"}");
    }

    for (u32 f = 0; f < p->cfg.flight_frames; ++f) {
        const SpanSlot* s = __atomic_load_n(&p->slots[f], __ATOMIC_ACQUIRE);
        if (s == NULL) continue;
        if (__atomic_load_n(&s->frame, __ATOMIC_ACQUIRE) == 0) continue;
        const u32 frame = __atomic_load_n(&s->frame, __ATOMIC_ACQUIRE);
        const u32 count = __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
        if (count > p->cfg.spans_per_frame) continue;
        const u64 t_first = __atomic_load_n(&s->t_first, __ATOMIC_ACQUIRE);
        const u64 t_last = __atomic_load_n(&s->t_last, __ATOMIC_ACQUIRE);
        tb_frame_mark(b, p, "B", frame, t_first);
        for (u32 i = 0; i < count; ++i) tb_span(b, p, &s->store[i]);
        tb_frame_mark(b, p, "E", frame, t_last);
    }
    tb_str(b, "]}\n");
}

b32 prof_trace_write(Profiler* p, Allocator* a, Str* out) {
    ASSERT(p != NULL && a != NULL && out != NULL);
    out->ptr = NULL;
    out->len = 0;

    TraceBuf dry;
    mem_zero(&dry, sizeof dry);
    dry.dry = 1;
    trace_render(&dry, p);
    if (dry.failed || dry.len == 0) return 0;

    char* ptr = (char*)mem_alloc(a, dry.len, 16);
    if (ptr == NULL) return 0;

    TraceBuf b;
    mem_zero(&b, sizeof b);
    b.alloc = a;
    b.ptr = ptr;
    b.cap = dry.len;
    trace_render(&b, p);
    if (b.failed || b.len != dry.len) {
        mem_free(a, ptr, dry.len, 16);
        return 0;
    }
    out->ptr = ptr;
    out->len = b.len;
    return 1;
}

void prof_trace_free(Allocator* a, Str out) {
    if (out.ptr != NULL) mem_free(a, (void*)out.ptr, out.len, 16);
}

/* ---- crash dump ----
   No engine allocations or locks, so it can be called as a best-effort dump
   from an exception filter: it reads the recorder into one small stack buffer
   and writes it. The collector publishes frame/count/spans atomically. */
static void dump_append(char* buf, usize cap, usize* len, const char* fmt, ...) {
    if (*len >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    const usize used = (usize)n < cap - *len ? (usize)n : cap - *len;
    *len += used;
}

b32 prof_crash_dump(Profiler* p, Str path) {
    ASSERT(p != NULL);
    char buf[8192];
    usize len = 0;

    dump_append(buf, sizeof buf, &len, "profiler ticks_per_sec %llu ticks_base %llu\n",
                (unsigned long long)p->ticks_per_sec, (unsigned long long)p->tsc_base);
    dump_append(buf, sizeof buf, &len, "records %llu unmatched %llu zones %u\n",
                (unsigned long long)p->stats.records, (unsigned long long)p->stats.unmatched,
                p->zone_count);

    for (u32 f = 0; f < p->cfg.flight_frames && len < sizeof buf - 256; ++f) {
        const SpanSlot* s = __atomic_load_n(&p->slots[f], __ATOMIC_ACQUIRE);
        if (s == NULL) continue;
        const u32 frame = __atomic_load_n(&s->frame, __ATOMIC_ACQUIRE);
        if (frame == 0) continue;
        const u32 count = __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
        if (count > p->cfg.spans_per_frame) continue;
        dump_append(buf, sizeof buf, &len, "frame %u spans %u\n", frame, count);
        /* The tail is the interesting part of a crash: the last spans made. */
        const u32 from = count > 64 ? count - 64 : 0;
        for (u32 i = from; i < count && len < sizeof buf - 256; ++i) {
            const ProfSpan* sp = &s->store[i];
            dump_append(buf, sizeof buf, &len, "  %s arg %u %llu..%llu t%u\n",
                        prof_zone_name(p, (ProfZoneId)sp->zone), sp->arg,
                        (unsigned long long)sp->t_begin, (unsigned long long)sp->t_end,
                        sp->thread);
        }
    }

    Span data;
    data.ptr = buf;
    data.len = len;
    return platform_fs_write_all(path, data);
}
