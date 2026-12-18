#include "core/events.h"

#include "alloc/alloc.h"
#include "tests/bench/bench.h"

/* M6 benchmark (ROADMAP M6): post + flush with one subscriber, for the record;
   ARCHITECTURE section 4 sets no threshold for the event bus.

   The binary does not link tests/test_alloc.c, so it carries the vm-backed
   allocator from alloc/alloc.h. The ring is drained every iteration: the ring
   cap is large enough for a batch, but a benchmark that only ever grew a
   backlog would measure the drop path. */

typedef struct BenchMsg {
    u32 seq;
    u32 pad[3];
} BenchMsg;

static u32 g_hits;

static void bench_handler(ThreadCtx* ctx, const EventType* t, const void* payload, void* user) {
    (void)ctx;
    (void)t;
    (void)user;
    g_hits += ((const BenchMsg*)payload)->seq;
}

typedef struct BenchArg {
    Events*    ev;
    ThreadCtx* ctx;
    EventType* type;
} BenchArg;

/* Batches of 256: one flush per batch keeps the ring from ever filling while
   still timing the posting path per event (the flush is amortized, and the
   report says so). */
static void bench_post(void* arg, usize iters) {
    BenchArg* b = (BenchArg*)arg;
    BenchMsg m;
    m.seq = 1;
    m.pad[0] = m.pad[1] = m.pad[2] = 0;
    usize left = iters;
    while (left != 0) {
        const usize batch = left < 256 ? left : 256;
        for (usize i = 0; i < batch; ++i) event_post(b->ctx, b->type, &m);
        event_flush(b->ev);
        left -= batch;
    }
}

/* Post without a subscriber: the record still crosses the ring and the
   staging arena, so this is the floor of the posting path. */
static void bench_post_unhandled(void* arg, usize iters) {
    BenchArg* b = (BenchArg*)arg;
    BenchMsg m;
    m.seq = 1;
    m.pad[0] = m.pad[1] = m.pad[2] = 0;
    usize left = iters;
    while (left != 0) {
        const usize batch = left < 256 ? left : 256;
        for (usize i = 0; i < batch; ++i) event_post(b->ctx, b->type, &m);
        event_flush(b->ev);
        left -= batch;
    }
}

int main(void) {
    AllocVmStats st;
    Allocator alloc = alloc_vm_create(&st);

    Events* ev = events_init(&alloc, NULL);
    if (ev == NULL) return 1;

    ThreadCtx ctx;
    if (!thread_ctx_init(&ctx, 0, 1 << 20, 1 << 20)) return 1;
    if (!events_attach_main(ev, &ctx)) return 1;

    EventType* hit = event_register(ev, "bench.hit", sizeof(BenchMsg));
    EventType* idle = event_register(ev, "bench.idle", sizeof(BenchMsg));
    if (hit == NULL || idle == NULL) return 1;
    if (!event_subscribe(ev, hit, bench_handler, NULL, 1)) return 1;

    BenchArg a;
    a.ev = ev;
    a.ctx = &ctx;

    a.type = hit;
    bench_report("event post+flush (1 sub)", bench_post, &a, 2000000, 0.0);
    a.type = idle;
    bench_report("event post+flush (0 subs)", bench_post_unhandled, &a, 2000000, 0.0);

    EventStats es;
    event_stats(ev, &es);
    printf("posted %llu, delivered %llu, dropped %llu (sum %u)\n",
           (unsigned long long)es.posted, (unsigned long long)es.delivered,
           (unsigned long long)es.dropped, g_hits != 0);

    events_detach(ev, &ctx);
    thread_ctx_destroy(&ctx);
    events_shutdown(ev);
    printf("alloc after shutdown: %llu live blocks\n",
           (unsigned long long)(st.allocs > st.frees ? st.allocs - st.frees : 0));
    return 0;
}
