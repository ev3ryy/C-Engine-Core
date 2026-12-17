#include "core/profiler.h"

#include "platform/platform.h"
#include "tests/bench/bench.h"

/* M3 benchmark (ROADMAP M3): a zone's begin+end against the ARCHITECTURE
   section 4 reference of ~20 ns. The profiler writes into a ring big enough
   to hold the run, so the number is the recording path (two clock reads plus
   two 16-byte stores), not the drop path. */

#if PROF_ENABLED

typedef struct BenchZone {
    ThreadCtx* ctx;
    ProfZoneId id;
} BenchZone;

static void bench_zone_begin_end(void* arg, usize iters) {
    BenchZone* z = (BenchZone*)arg;
    for (usize i = 0; i < iters; ++i) {
        prof_begin(z->ctx, z->id, (u32)i);
        prof_end(z->ctx);
    }
}

static void bench_scope_macro(void* arg, usize iters) {
    BenchZone* z = (BenchZone*)arg;
    for (usize i = 0; i < iters; ++i) {
        PROF_ZONE(z->ctx, z->id);
        bench_sink(&i);
    }
}

#endif

int main(void) {
    platform_init();

#if PROF_ENABLED
    ProfConfig cfg = prof_config_default();
    cfg.ring_cap = 1u << 20; /* hold the run: a dropped record would time the drop path */
    AllocVmStats st;
    Allocator alloc = alloc_vm_create(&st);
    Profiler* p = prof_init(&alloc, &cfg);
    if (p == NULL) return 1;

    ThreadCtx ctx;
    if (!thread_ctx_init(&ctx, 0, 1 << 16, 1 << 16)) return 1;
    if (!prof_attach(p, &ctx)) return 1;

    BenchZone z;
    z.ctx = &ctx;
    z.id = prof_zone_id(p, "bench_zone");
    if (z.id == PROF_ZONE_NONE) return 1;

    bench_report("profiler zone begin+end", bench_zone_begin_end, &z, 200000, 20.0);
    bench_report("profiler PROF_ZONE (scope)", bench_scope_macro, &z, 200000, 20.0);

    /* Drain what the run recorded: a ring left full would fail shutdown. */
    prof_frame_mark(&ctx);
    prof_collect(p, 1);
    prof_detach(p, &ctx);
    thread_ctx_destroy(&ctx);
    prof_shutdown(p);
#else
    printf("profiler disabled in this config: nothing to measure\n");
#endif

    platform_shutdown();
    return 0;
}
