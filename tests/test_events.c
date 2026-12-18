#include "core/events.h"

#include <stdio.h>
#include <string.h>

#include "base/mem.h"
#include "platform/platform.h"
#include "tests/test.h"
#include "tests/test_alloc.h"

/* M6 test matrix (ARCHITECTURE section 3, ROADMAP M6): delivery order inside
   one thread and across threads, owner unsubscribe, the id collision refusal,
   payload lifetime through the flush, drops on a full ring and their accounting,
   reentrancy (a handler that posts or unsubscribes), and the debug assertion
   that a subscription cannot appear in the middle of a delivery. */

typedef struct Msg {
    u32 src; /* worker id; the frame thread is 0 */
    u32 seq;
    u32 pad[2];
} Msg;

typedef struct EvFixture {
    AllocVmStats vst;
    Allocator    alloc;
    Events*      ev;
    ThreadCtx    ctx;
    EventType*   msg;
    EventType*   big; /* a payload larger than the ring's spare room */
} EvFixture;

#define EV_TEST_MSG_SIZE 16

static void fixture_open(EvFixture* f, const EventsConfig* cfg) {
    f->alloc = alloc_vm_create(&f->vst);
    f->ev = events_init(&f->alloc, cfg);
    TEST_ASSERT(f->ev != NULL);
    TEST_ASSERT(thread_ctx_init(&f->ctx, 0, 1 << 16, 1 << 16));
    TEST_ASSERT(events_attach_main(f->ev, &f->ctx));
    f->msg = event_register(f->ev, "msg", sizeof(Msg));
    f->big = NULL;
    TEST_ASSERT(f->msg != NULL);
}

static void fixture_close(EvFixture* f) {
    event_flush(f->ev);
    events_detach(f->ev, &f->ctx);
    thread_ctx_destroy(&f->ctx);
    events_shutdown(f->ev);
    TEST_ASSERT_EQ(f->vst.allocs, f->vst.frees, "%llu");
    TEST_ASSERT_EQ(f->vst.committed, 0, "%llu");
}

/* ---- recording handler ---- */

#define REC_MAX 256

typedef struct Recorder {
    EventType* type;
    u32        count;
    u32        owner_seen;
    b32        post_again;
    b32        posted_once;
    EventType* post_type;
    b32        unsubscribe_self;
    Events*    bus;
    OwnerId    self;
    Msg        seen[REC_MAX];
    u64        payload_ptr; /* first payload pointer, for the lifetime test */
} Recorder;

static void rec_fn(ThreadCtx* ctx, const EventType* t, const void* payload, void* user) {
    (void)ctx;
    Recorder* r = (Recorder*)user;
    TEST_ASSERT(t == r->type);
    if (r->count == 0) r->payload_ptr = (u64)(uintptr_t)payload;
    if (r->count < REC_MAX) mem_copy(&r->seen[r->count], payload, sizeof(Msg));
    ++r->count;
    if (r->unsubscribe_self) event_unsubscribe_owner(r->bus, r->self);
    /* Once only: a handler that re-posted on every delivery would keep its own
       ring nonempty and the fixture's final flush could never drain it. */
    if (r->post_again && !r->posted_once) {
        r->posted_once = 1;
        event_post(ctx, r->post_type, payload);
    }
}

/* ---- types and interning ---- */

TEST(events_register_interns_and_refuses) {
    EvFixture f;
    fixture_open(&f, NULL);

    /* Same name, same type; the registry owns its copy of the name. */
    char buf[64];
    mem_copy(buf, "temporary_event", 15);
    buf[15] = '\0';
    EventType* t = event_register(f.ev, buf, 4);
    TEST_ASSERT(t != NULL);
    mem_set(buf, 'X', sizeof buf);
    TEST_ASSERT(strcmp(t->name.ptr, "temporary_event") == 0);
    TEST_ASSERT_EQ((usize)t->name.len, 15, "%llu");
    TEST_ASSERT(event_register(f.ev, "temporary_event", 4) == t);

    /* The name is what identifies a type: a size mismatch on the second call
       returns the first registration rather than mutating it. */
    TEST_ASSERT_EQ(event_register(f.ev, "temporary_event", 99)->size, (usize)4, "%llu");

    /* A name past the limit is refused, not truncated. */
    char long_name[EVENTS_NAME_MAX + 40];
    for (usize i = 0; i < sizeof long_name - 1; ++i) long_name[i] = 'a';
    long_name[sizeof long_name - 1] = '\0';
    TEST_ASSERT(event_register(f.ev, long_name, 1) == NULL);
    TEST_ASSERT(event_register(f.ev, "", 1) == NULL);

    /* A payload no ring can hold is refused at registration. */
    TEST_ASSERT(event_register(f.ev, "too_big", events_config_default().ring_cap) == NULL);

    EventStats st;
    event_stats(f.ev, &st);
    TEST_ASSERT_EQ(st.types, 2, "%llu"); /* msg + temporary_event; refusals add nothing */
    fixture_close(&f);
}

/* Two names whose hashes collide must be refused, not aliased: an aliased id
   would deliver one plugin's events to the other's handler. A real 64-bit
   collision is not constructible in a test, so the id is injected. */
TEST(events_register_refuses_id_collision) {
    EvFixture f;
    fixture_open(&f, NULL);

    EventType* a = event_register_dbg(f.ev, "collide_a", 8, 0x123456789ABCDEF0ull);
    TEST_ASSERT(a != NULL);
    TEST_ASSERT(event_register_dbg(f.ev, "collide_b", 8, 0x123456789ABCDEF0ull) == NULL);
    /* The same name and id is the same type, not a collision. */
    TEST_ASSERT(event_register_dbg(f.ev, "collide_a", 8, 0x123456789ABCDEF0ull) == a);

    EventStats st;
    event_stats(f.ev, &st);
    TEST_ASSERT_EQ(st.types, 2, "%llu");
    fixture_close(&f);
}

TEST(events_table_rejects_past_max) {
    EventsConfig cfg;
    cfg = events_config_default();
    cfg.max_types = 2;
    EvFixture f;
    fixture_open(&f, &cfg);
    TEST_ASSERT(event_register(f.ev, "one_more", 4) != NULL);
    TEST_ASSERT(event_register(f.ev, "past_max", 4) == NULL);
    /* A refused registration is not corrupting: the existing types resolve. */
    TEST_ASSERT(event_register(f.ev, "one_more", 4) != NULL);
    fixture_close(&f);
}

/* ---- delivery order ---- */

TEST(events_flush_preserves_post_order) {
    EvFixture f;
    fixture_open(&f, NULL);
    Recorder rec;
    mem_zero(&rec, sizeof rec);
    rec.type = f.msg;
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_fn, &rec, 7));

    for (u32 i = 0; i < 100; ++i) {
        Msg m;
        m.src = 0;
        m.seq = i;
        m.pad[0] = 0;
        m.pad[1] = 0;
        event_post(&f.ctx, f.msg, &m);
    }
    /* Nothing is delivered before the flush: queued means queued. */
    TEST_ASSERT_EQ(rec.count, 0, "%llu");
    event_flush(f.ev);
    TEST_ASSERT_EQ(rec.count, 100, "%llu");
    for (u32 i = 0; i < 100; ++i) TEST_ASSERT_EQ(rec.seen[i].seq, i, "%llu");

    EventStats st;
    event_stats(f.ev, &st);
    TEST_ASSERT_EQ(st.posted, 100, "%llu");
    TEST_ASSERT_EQ(st.delivered, 100, "%llu");
    TEST_ASSERT_EQ(st.dropped, 0, "%llu");
    fixture_close(&f);
}

TEST(events_immediate_delivers_now) {
    EvFixture f;
    fixture_open(&f, NULL);
    Recorder rec;
    mem_zero(&rec, sizeof rec);
    rec.type = f.msg;
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_fn, &rec, 7));

    Msg m;
    m.src = 0;
    m.seq = 42;
    m.pad[0] = m.pad[1] = 0;
    event_post_immediate(f.ev, &f.ctx, f.msg, &m);
    TEST_ASSERT_EQ(rec.count, 1, "%llu");
    TEST_ASSERT_EQ(rec.seen[0].seq, 42, "%llu");
    event_flush(f.ev); /* the immediate post was not queued */
    TEST_ASSERT_EQ(rec.count, 1, "%llu");

    EventStats st;
    event_stats(f.ev, &st);
    TEST_ASSERT_EQ(st.posted, 1, "%llu");
    TEST_ASSERT_EQ(st.delivered, 1, "%llu");
    fixture_close(&f);
}

/* ---- owner unsubscribe ---- */

static void rec_silent(ThreadCtx* ctx, const EventType* t, const void* payload, void* user) {
    (void)ctx;
    (void)t;
    (void)payload;
    ++*(u32*)user;
}

TEST(events_unsubscribe_by_owner) {
    EvFixture f;
    fixture_open(&f, NULL);
    u32 a = 0;
    u32 b = 0;
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_silent, &a, 11));
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_silent, &b, 12));

    Msg m;
    mem_zero(&m, sizeof m);
    event_post(&f.ctx, f.msg, &m);
    event_flush(f.ev);
    TEST_ASSERT_EQ(a, 1, "%llu");
    TEST_ASSERT_EQ(b, 1, "%llu");

    event_unsubscribe_owner(f.ev, 11);
    event_post(&f.ctx, f.msg, &m);
    event_flush(f.ev);
    TEST_ASSERT_EQ(a, 1, "%llu"); /* silent even though the post happened */
    TEST_ASSERT_EQ(b, 2, "%llu");

    /* A post after every unsubscribe still counts as delivered: the record
       reached the bus and no handler was left to call. */
    event_unsubscribe_owner(f.ev, 12);
    event_post(&f.ctx, f.msg, &m);
    event_flush(f.ev);
    EventStats st;
    event_stats(f.ev, &st);
    TEST_ASSERT_EQ(st.delivered, 3, "%llu");
    TEST_ASSERT_EQ(st.subs, 0, "%llu");
    fixture_close(&f);
}

TEST(events_subscribe_slot_limit) {
    EvFixture f;
    fixture_open(&f, NULL);
    u32 n = 0;
    for (u32 i = 0; i < EVENTS_MAX_SUBS; ++i) {
        TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_silent, &n, 100 + i));
    }
    TEST_ASSERT(!event_subscribe(f.ev, f.msg, rec_silent, &n, 999));
    /* A freed slot is usable again. */
    event_unsubscribe_owner(f.ev, 100);
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_silent, &n, 999));

    EventStats st;
    event_stats(f.ev, &st);
    TEST_ASSERT_EQ(st.subs, EVENTS_MAX_SUBS, "%llu");
    fixture_close(&f);
}

/* ---- payload lifetime ---- */

TEST(events_payload_lives_through_flush_only) {
    EvFixture f;
    fixture_open(&f, NULL);
    Recorder rec;
    mem_zero(&rec, sizeof rec);
    rec.type = f.msg;
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_fn, &rec, 1));

    Msg m;
    mem_copy(&m, "0123456789abcdef", sizeof m);
    event_post(&f.ctx, f.msg, &m);
    /* The caller's buffer may change before delivery: the ring holds a copy. */
    mem_set(&m, 0xEE, sizeof m);
    event_flush(f.ev);
    TEST_ASSERT_EQ(rec.count, 1, "%llu");
    TEST_ASSERT(memcmp(&rec.seen[0], "0123456789abcdef", sizeof m) == 0);

    /* The staging arena is reset at the next flush, so the second delivery
       gets the same address. Reading the first payload now would be a
       use-after-reset, which the contract forbids. */
    const u64 first = rec.payload_ptr;
    rec.count = 0;
    event_post(&f.ctx, f.msg, &m);
    event_flush(f.ev);
    TEST_ASSERT_EQ(rec.payload_ptr, first, "%llu");
    fixture_close(&f);
}

/* ---- overflow ---- */

TEST(events_full_ring_drops_and_counts) {
    EventsConfig cfg;
    cfg = events_config_default();
    cfg.ring_cap = 256;
    EvFixture f;
    fixture_open(&f, &cfg);
    Recorder rec;
    mem_zero(&rec, sizeof rec);
    rec.type = f.msg;
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_fn, &rec, 1));

    /* 24-byte records in a 256-byte ring: ten fit, the eleventh is refused. */
    Msg m;
    mem_zero(&m, sizeof m);
    for (u32 i = 0; i < 40; ++i) {
        m.seq = i;
        event_post(&f.ctx, f.msg, &m);
    }
    EventStats before;
    event_stats(f.ev, &before);
    TEST_ASSERT(before.dropped > 0);

    event_flush(f.ev);
    EventStats st;
    event_stats(f.ev, &st);
    TEST_ASSERT_EQ(st.dropped, 30, "%llu");
    TEST_ASSERT_EQ(st.posted, 10, "%llu");
    TEST_ASSERT_EQ(st.delivered, 10, "%llu");
    /* Whole records only: the retained ones are the first ten, in order. */
    TEST_ASSERT_EQ(rec.count, 10, "%llu");
    for (u32 i = 0; i < rec.count; ++i) TEST_ASSERT_EQ(rec.seen[i].seq, i, "%llu");
    fixture_close(&f);
}

/* A record that straddles the ring's end must still arrive whole. The ring is
   filled, drained and refilled so the write cursor lands mid-record; the
   payload check is what a non-wrap-aware copy would fail. */
TEST(events_records_wrap_intact) {
    EventsConfig cfg;
    cfg = events_config_default();
    cfg.ring_cap = 128;
    EvFixture f;
    fixture_open(&f, &cfg);
    Recorder rec;
    mem_zero(&rec, sizeof rec);
    rec.type = f.msg;
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_fn, &rec, 1));

    u32 next = 0;
    for (u32 round = 0; round < 50; ++round) {
        for (u32 i = 0; i < 3; ++i) {
            Msg m;
            mem_zero(&m, sizeof m);
            m.seq = next++;
            m.pad[0] = 0xA5A5A5A5u;
            m.pad[1] = 0x5A5A5A5Au;
            event_post(&f.ctx, f.msg, &m);
        }
        event_flush(f.ev);
    }
    TEST_ASSERT_EQ(rec.count, next < REC_MAX ? next : REC_MAX, "%llu");
    for (u32 i = 0; i < rec.count; ++i) {
        TEST_ASSERT_EQ(rec.seen[i].seq, i, "%llu");
        TEST_ASSERT_EQ(rec.seen[i].pad[0], 0xA5A5A5A5u, "%llu");
        TEST_ASSERT_EQ(rec.seen[i].pad[1], 0x5A5A5A5Au, "%llu");
    }
    EventStats st;
    event_stats(f.ev, &st);
    TEST_ASSERT_EQ(st.dropped, 0, "%llu");
    fixture_close(&f);
}

/* ---- reentrancy ---- */

TEST(events_handler_may_post_and_next_flush_takes_it) {
    EvFixture f;
    fixture_open(&f, NULL);
    Recorder rec;
    mem_zero(&rec, sizeof rec);
    rec.type = f.msg;
    rec.post_again = 1;
    rec.post_type = f.msg;
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_fn, &rec, 1));

    Msg m;
    mem_zero(&m, sizeof m);
    event_post(&f.ctx, f.msg, &m);
    event_flush(f.ev);      /* delivers one, which posts one */
    TEST_ASSERT_EQ(rec.count, 1, "%llu");
    event_flush(f.ev);      /* delivers the one posted while flushing */
    TEST_ASSERT_EQ(rec.count, 2, "%llu");
    fixture_close(&f);
}

TEST(events_handler_may_unsubscribe_its_own_owner) {
    EvFixture f;
    fixture_open(&f, NULL);
    Recorder rec;
    mem_zero(&rec, sizeof rec);
    rec.type = f.msg;
    rec.bus = f.ev;
    rec.self = 77;
    rec.unsubscribe_self = 1;
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_fn, &rec, 77));

    Msg m;
    mem_zero(&m, sizeof m);
    event_post(&f.ctx, f.msg, &m);
    event_post(&f.ctx, f.msg, &m);
    event_flush(f.ev);
    /* The first delivery unsubscribed the owner; the second record finds no
       live subscription. */
    TEST_ASSERT_EQ(rec.count, 1, "%llu");
    EventStats st;
    event_stats(f.ev, &st);
    TEST_ASSERT_EQ(st.delivered, 2, "%llu");
    TEST_ASSERT_EQ(st.subs, 0, "%llu");
    fixture_close(&f);
}

/* The debug assertion that a subscription cannot appear in the middle of a
   delivery. It has to be observed by a process that dies, so it is a crash
   test (the harness's child-process path). */
static void subscribe_inside_handler(ThreadCtx* ctx, const EventType* t, const void* payload,
                                     void* user) {
    (void)ctx;
    (void)payload;
    Events* ev = (Events*)user;
    event_subscribe(ev, (EventType*)t, subscribe_inside_handler, user, 5);
}

TEST(events_subscribe_inside_handler_body) {
    AllocVmStats vst;
    Allocator a = alloc_vm_create(&vst);
    Events* ev = events_init(&a, NULL);
    if (ev == NULL) return;
    ThreadCtx ctx;
    if (!thread_ctx_init(&ctx, 0, 1 << 16, 1 << 16)) return;
    if (!events_attach_main(ev, &ctx)) return;
    EventType* t = event_register(ev, "cb", 4);
    if (t == NULL) return;
    event_subscribe(ev, t, subscribe_inside_handler, ev, 1);
    u32 x = 0;
    event_post_immediate(ev, &ctx, t, &x); /* the assert fires inside */
}

TEST(events_subscribe_inside_handler_asserts) {
#if ASSERT_ENABLED
    TEST_ASSERT(test_child_expect_abort("events_subscribe_inside_handler_body"));
#else
    TEST_ASSERT(!test_child_expect_abort("events_subscribe_inside_handler_body"));
#endif
}

/* ---- threads ---- */

typedef struct Worker {
    Events*   ev;
    ThreadCtx ctx;
    EventType* type;
    u32       id;
    u32       count;
    b32       detach; /* leave records behind on purpose */
} Worker;

static Worker g_workers[4];

static void worker_fn(void* arg) {
    Worker* w = (Worker*)arg;
    for (u32 i = 0; i < w->count; ++i) {
        Msg m;
        m.src = w->id;
        m.seq = i;
        m.pad[0] = w->id;
        m.pad[1] = i;
        event_post(&w->ctx, w->type, &m);
    }
}

TEST(events_worker_threads_deliver_in_per_thread_order) {
    EvFixture f;
    fixture_open(&f, NULL);
    Recorder rec;
    mem_zero(&rec, sizeof rec);
    rec.type = f.msg;
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_fn, &rec, 1));

    enum { WORKERS = 4, PER_WORKER = 50 };
    Thread* threads[WORKERS];
    for (u32 i = 0; i < WORKERS; ++i) {
        Worker* w = &g_workers[i];
        mem_zero(w, sizeof *w);
        w->ev = f.ev;
        w->type = f.msg;
        w->id = i + 1;
        w->count = PER_WORKER;
        TEST_ASSERT(thread_ctx_init(&w->ctx, i + 1, 1 << 16, 1 << 16));
        TEST_ASSERT(events_attach(f.ev, &w->ctx));
        threads[i] = platform_thread_create(worker_fn, w, "ev-worker", &w->ctx);
        TEST_ASSERT(threads[i] != NULL);
    }
    for (u32 i = 0; i < WORKERS; ++i) platform_thread_join(threads[i]);
    event_flush(f.ev);

    TEST_ASSERT_EQ(rec.count, WORKERS * PER_WORKER, "%llu");
    /* Each ring drains in post order, so one worker's events are contiguous
       and their sequence numbers strictly increase. */
    u32 expected_seq = 0;
    u32 last_src = 0;
    for (u32 i = 0; i < rec.count; ++i) {
        const Msg* m = &rec.seen[i];
        if (m->src != last_src) {
            last_src = m->src;
            expected_seq = 0;
        }
        TEST_ASSERT_EQ(m->seq, expected_seq, "%llu");
        TEST_ASSERT_EQ(m->pad[0], m->src, "%llu");
        TEST_ASSERT_EQ(m->pad[1], m->seq, "%llu");
        ++expected_seq;
    }
    EventStats st;
    event_stats(f.ev, &st);
    TEST_ASSERT_EQ(st.dropped, 0, "%llu");
    TEST_ASSERT_EQ(st.delivered, WORKERS * PER_WORKER, "%llu");

    for (u32 i = 0; i < WORKERS; ++i) {
        events_detach(f.ev, &g_workers[i].ctx);
        thread_ctx_destroy(&g_workers[i].ctx);
    }
    fixture_close(&f);
}

/* A worker that detaches before the flush leaves records behind; the next
   flush must still deliver them (same rule as the profiler's drained-on-
   detach rings). */
TEST(events_detach_before_flush_keeps_records) {
    EvFixture f;
    fixture_open(&f, NULL);
    Recorder rec;
    mem_zero(&rec, sizeof rec);
    rec.type = f.msg;
    TEST_ASSERT(event_subscribe(f.ev, f.msg, rec_fn, &rec, 1));

    Worker w;
    mem_zero(&w, sizeof w);
    w.ev = f.ev;
    w.type = f.msg;
    w.id = 9;
    w.count = 5;
    TEST_ASSERT(thread_ctx_init(&w.ctx, 1, 1 << 16, 1 << 16));
    TEST_ASSERT(events_attach(f.ev, &w.ctx));
    Thread* t = platform_thread_create(worker_fn, &w, "ev-detach", &w.ctx);
    TEST_ASSERT(t != NULL);
    platform_thread_join(t);
    events_detach(f.ev, &w.ctx); /* no flush in between */
    thread_ctx_destroy(&w.ctx);

    event_flush(f.ev);
    TEST_ASSERT_EQ(rec.count, 5, "%llu");
    for (u32 i = 0; i < 5; ++i) TEST_ASSERT_EQ(rec.seen[i].seq, i, "%llu");
    fixture_close(&f);
}

/* Attachment is bounded and one ring per context: the refusal has to be
   visible, not silent. */
TEST(events_attach_limits) {
    EventsConfig cfg;
    cfg = events_config_default();
    cfg.max_threads = 2;
    EvFixture f;
    fixture_open(&f, &cfg);

    ThreadCtx extra[3];
    TEST_ASSERT(thread_ctx_init(&extra[0], 1, 1 << 16, 1 << 16));
    TEST_ASSERT(events_attach(f.ev, &extra[0]));
    TEST_ASSERT(!events_attach(f.ev, &extra[0])); /* already attached */
    TEST_ASSERT(thread_ctx_init(&extra[1], 2, 1 << 16, 1 << 16));
    TEST_ASSERT(!events_attach(f.ev, &extra[1])); /* the frame ring + one */

    events_detach(f.ev, &extra[0]);
    TEST_ASSERT(events_attach(f.ev, &extra[1]));
    events_detach(f.ev, &extra[1]);
    thread_ctx_destroy(&extra[0]);
    thread_ctx_destroy(&extra[1]);
    fixture_close(&f);
}

void tests_register(TestList* l) {
    TEST_ADD(l, events_register_interns_and_refuses);
    TEST_ADD(l, events_register_refuses_id_collision);
    TEST_ADD(l, events_table_rejects_past_max);
    TEST_ADD(l, events_flush_preserves_post_order);
    TEST_ADD(l, events_immediate_delivers_now);
    TEST_ADD(l, events_unsubscribe_by_owner);
    TEST_ADD(l, events_subscribe_slot_limit);
    TEST_ADD(l, events_payload_lives_through_flush_only);
    TEST_ADD(l, events_full_ring_drops_and_counts);
    TEST_ADD(l, events_records_wrap_intact);
    TEST_ADD(l, events_handler_may_post_and_next_flush_takes_it);
    TEST_ADD(l, events_handler_may_unsubscribe_its_own_owner);
    TEST_ADD(l, events_worker_threads_deliver_in_per_thread_order);
    TEST_ADD(l, events_detach_before_flush_keeps_records);
    TEST_ADD(l, events_attach_limits);
    TEST_ADD(l, events_subscribe_inside_handler_asserts);
    TEST_ADD_CRASH(l, events_subscribe_inside_handler_body);
}
