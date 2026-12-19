#include "core/profiler.h"

#include <stdio.h>
#include <string.h>

#include "base/hash.h"
#include "base/mem.h"
#include "base/str.h"
#include "core/events.h"
#include "platform/platform.h"
#include "tests/test.h"
#include "tests/trace_check.h"

/* Test matrix: record integrity with
   concurrent writers (one ring per thread, drained after the join), ring wrap
   and flight-recorder depth, trace JSON validity through the in-tree
   validator, zone interning, unmatched spans, the crash dump, and a disabled
   build carrying no recording.

   Every fixture asserts that the allocator it gave the profiler got every
   byte back: a profiler that leaks would otherwise be missed until shutdown. */

static TraceList g_trace; /* static: a multi-MB list does not belong on the stack */

typedef struct ProfFixture {
    AllocVmStats vst;
    Allocator    alloc;
    Profiler*    p;
    ThreadCtx    main_ctx;
    ProfZoneId   z_main;
    ProfZoneId   z_child;
} ProfFixture;

static void fixture_open(ProfFixture* f, const ProfConfig* cfg) {
    f->alloc = alloc_vm_create(&f->vst);
    f->p = prof_init(&f->alloc, cfg);
    TEST_ASSERT(f->p != NULL);
    TEST_ASSERT(thread_ctx_init(&f->main_ctx, 0, 1 << 20, 1 << 20));
    TEST_ASSERT(prof_attach(f->p, &f->main_ctx));
    f->z_main = prof_zone_id(f->p, "main_zone");
    f->z_child = prof_zone_id(f->p, "child_zone");
    TEST_ASSERT(f->z_main != PROF_ZONE_NONE);
    TEST_ASSERT(f->z_child != PROF_ZONE_NONE);
}

/* Detaches, drains and frees. The caller has already collected; shutdown
   asserts the rings are empty, so a record left in a ring fails there. */
static void fixture_close(ProfFixture* f) {
    prof_detach(f->p, &f->main_ctx);
    thread_ctx_destroy(&f->main_ctx);
    prof_shutdown(f->p);
    TEST_ASSERT_EQ(f->vst.allocs, f->vst.frees, "%llu");
    TEST_ASSERT_EQ(f->vst.committed, 0, "%llu");
}

/* An empty frame's span, then the barrier. Explicit begin/end, not PROF_ZONE:
   the macro closes at the end of its own block, which is this function's, not
   the caller's. */
static void fixture_frame(ProfFixture* f) {
    prof_begin(&f->main_ctx, f->z_main, 0);
    prof_end(&f->main_ctx);
}

static void fixture_barrier(ProfFixture* f, u32 frame) {
    prof_frame_mark(&f->main_ctx);
    prof_collect(f->p, frame);
}

/* Parses the profiler's trace into g_trace and asserts it is valid JSON.
   Unused when every caller sits behind PROF_ENABLED. */
MAYBE_UNUSED static void fixture_parse_trace(ProfFixture* f) {
    Str json;
    TEST_ASSERT(prof_trace_write(f->p, &f->alloc, &json));
    trace_parse(json, &g_trace);
    prof_trace_free(&f->alloc, json);
    TEST_ASSERT_MSG(g_trace.ok, g_trace.err ? g_trace.err : "trace did not parse");
}

/* ---- the no-op paths ----
   Two contracts, one test, whichever build is running: an unprofiled context
   records nothing (PROF_ENABLED=0 or no prof_attach), and PROF_ZONE_NONE is
   always a no-op. The release config sets PROF_ENABLED=0, so `build release`
   is what compiles the stub path; `build test` covers the enabled one. */

TEST(prof_noop_paths_record_nothing) {
    ThreadCtx bare;
    TEST_ASSERT(thread_ctx_init(&bare, 0, 1 << 16, 1 << 16));
    PROF_ZONE(&bare, PROF_ZONE_NONE);
    prof_begin(&bare, PROF_ZONE_NONE, 0);
    prof_end(&bare);
    TEST_ASSERT(bare.prof == NULL);

    ProfFixture f;
    fixture_open(&f, NULL);
    /* Attached, but NONE never records: the callsite that has no id yet must
       cost nothing and leave the ring untouched. prof_end is not called with
       NONE (it takes no id), so it stays out of this block. */
    {
        PROF_ZONE(&f.main_ctx, PROF_ZONE_NONE);
        prof_begin(&f.main_ctx, PROF_ZONE_NONE, 0);
    }
    fixture_barrier(&f, 1);
    ProfStats st;
    prof_stats(f.p, &st);
    /* No spans: the only record is the barrier mark, frame bookkeeping that
       no zone-level call may add to. PROF_ENABLED=0 writes nothing at all. */
#if PROF_ENABLED
    TEST_ASSERT_EQ(st.records, 1, "%llu");
#else
    TEST_ASSERT_EQ(st.records, 0, "%llu");
#endif
    TEST_ASSERT_EQ(st.unmatched, 0, "%llu");
    fixture_close(&f);
    thread_ctx_destroy(&bare);
}

/* ---- interning ---- */

TEST(prof_zone_ids_intern_and_survive) {
    ProfFixture f;
    fixture_open(&f, NULL);

    const ProfZoneId a = prof_zone_id(f.p, "physics");
    const ProfZoneId b = prof_zone_id(f.p, "physics");
    const ProfZoneId c = prof_zone_id(f.p, "render");
    TEST_ASSERT_EQ(a, b, "%llu");
    TEST_ASSERT(c != a);

    /* The name is host memory: overwriting the caller's buffer must not
       change what the registry reports, because a plugin's literal may go
       away when its DLL is unloaded. */
    char buf[64];
    mem_copy(buf, "temporary_name", 15);
    const ProfZoneId d = prof_zone_id(f.p, buf);
    mem_set(buf, 'X', sizeof buf);
    TEST_ASSERT(strcmp(prof_zone_name(f.p, d), "temporary_name") == 0);
    TEST_ASSERT(strcmp(prof_zone_name(f.p, a), "physics") == 0);
    TEST_ASSERT(strcmp(prof_zone_name(f.p, PROF_ZONE_NONE), "") == 0);

    /* Long names truncate to PROF_NAME_MAX, never past it. */
    char long_name[PROF_NAME_MAX + 40];
    for (usize i = 0; i < PROF_NAME_MAX + 30; ++i) long_name[i] = (char)('a' + (int)(i % 26));
    long_name[PROF_NAME_MAX + 30] = '\0';
    const ProfZoneId e = prof_zone_id(f.p, long_name);
    TEST_ASSERT(e != PROF_ZONE_NONE);
    TEST_ASSERT_EQ(strlen(prof_zone_name(f.p, e)), PROF_NAME_MAX, "%llu");

    ProfStats st;
    prof_stats(f.p, &st);
    TEST_ASSERT_EQ(st.zones, 6, "%llu"); /* main, child, physics, render, temporary, long */
    fixture_close(&f);
}

/* Distinct names must never share an id, however their hashes look. The
   case that aliases is a folded sentinel: if the table stores hash|bit31 and
   treats that as occupied, two names whose 32-bit hashes differ only in bit
   31 resolve to one slot and one id. This builds exactly that pair from the
   real hash function and asserts both survive as separate zones. */
TEST(prof_zone_distinct_names_never_alias) {
    ProfConfig cfg;
    cfg = prof_config_default();
    cfg.max_zones = 512;
    ProfFixture f;
    fixture_open(&f, &cfg);

    /* Insert each name's full hash into an open table, then look up the
       partner h ^ bit31. A pair whose hashes differ only in bit 31 is exactly
       what a folded sentinel cannot tell apart. ~65k names give a match with
       probability ~1/2; 256k make a miss vanishingly unlikely, in one pass. */
    enum { CAND = 1u << 18, TBL = 1u << 19 };
    static u32 tbl_hash[TBL];  /* static: these do not belong on the stack */
    static u32 tbl_owner[TBL]; /* name index + 1; 0 = free */
    mem_zero(tbl_hash, sizeof tbl_hash);
    mem_zero(tbl_owner, sizeof tbl_owner);
    for (u32 i = 0; i < CAND; ++i) {
        char s[16];
        const int n = snprintf(s, sizeof s, "z%u", i);
        const u32 h = (u32)hash_bytes(s, (usize)n);
        u32 slot = (h * 2654435761u) & (TBL - 1);
        while (tbl_owner[slot] != 0) slot = (slot + 1) & (TBL - 1);
        tbl_hash[slot] = h;
        tbl_owner[slot] = i + 1;
    }

    u32 found_a = 0;
    u32 found_b = 0;
    b32 found = 0;
    for (u32 i = 0; i < CAND && !found; ++i) {
        char s[16];
        const int n = snprintf(s, sizeof s, "z%u", i);
        const u32 want = (u32)hash_bytes(s, (usize)n) ^ 0x80000000u;
        u32 slot = (want * 2654435761u) & (TBL - 1);
        while (tbl_owner[slot] != 0) {
            if (tbl_hash[slot] == want) {
                found_a = i;
                found_b = tbl_owner[slot] - 1;
                found = 1;
                break;
            }
            slot = (slot + 1) & (TBL - 1);
        }
    }
    TEST_ASSERT_MSG(found, "no bit-31-differing pair among 256k names");

    char name_a[16];
    char name_b[16];
    snprintf(name_a, sizeof name_a, "z%u", found_a);
    snprintf(name_b, sizeof name_b, "z%u", found_b);
    const ProfZoneId ia = prof_zone_id(f.p, name_a);
    const ProfZoneId ib = prof_zone_id(f.p, name_b);
    TEST_ASSERT(ia != PROF_ZONE_NONE && ib != PROF_ZONE_NONE);
    TEST_ASSERT_MSG(ia != ib, "two names whose hashes differ in bit 31 shared an id");
    TEST_ASSERT(strcmp(prof_zone_name(f.p, ia), name_a) == 0);
    TEST_ASSERT(strcmp(prof_zone_name(f.p, ib), name_b) == 0);

    /* Interning stays stable for the pair and for a batch around it. */
    TEST_ASSERT_EQ(prof_zone_id(f.p, name_a), ia, "%llu");
    TEST_ASSERT_EQ(prof_zone_id(f.p, name_b), ib, "%llu");
    for (u32 i = 0; i < 200; ++i) {
        char n[16];
        snprintf(n, sizeof n, "zone_%u", i);
        const ProfZoneId id = prof_zone_id(f.p, n);
        TEST_ASSERT(id != PROF_ZONE_NONE);
        TEST_ASSERT(strcmp(prof_zone_name(f.p, id), n) == 0);
    }
    fixture_close(&f);
}

/* The hash table is wider than the zone count (mask+1 >= 2*max_zones), and
   names/zone_id are indexed by table slot, not by id. Fill the table to its
   limit so slots past max_zones are used: a table sized max_zones+1 instead
   of mask+1 overruns here, which ASan catches. */
TEST(prof_zone_full_table_stays_in_bounds) {
    ProfConfig cfg;
    cfg = prof_config_default();
    cfg.max_zones = 64; /* mask = 127: slots up to 127, ids only to 64 */
    ProfFixture f;
    fixture_open(&f, &cfg); /* interns two of the 64 */
    u32 interned = 2;
    for (u32 i = 0; i < 200 && interned < cfg.max_zones; ++i) {
        char n[16];
        snprintf(n, sizeof n, "fill_%u", i);
        if (prof_zone_id(f.p, n) != PROF_ZONE_NONE) ++interned;
    }
    ProfStats st;
    prof_stats(f.p, &st);
    TEST_ASSERT_EQ(st.zones, cfg.max_zones, "%llu");
    /* Every id still resolves to the name it was given. */
    for (u32 i = 0; i < 200; ++i) {
        char n[16];
        snprintf(n, sizeof n, "fill_%u", i);
        const ProfZoneId id = prof_zone_id(f.p, n);
        if (id == PROF_ZONE_NONE) continue; /* past the fill, refused */
        TEST_ASSERT(strcmp(prof_zone_name(f.p, id), n) == 0);
    }
    fixture_close(&f);
}

TEST(prof_zone_table_rejects_past_max) {
    ProfConfig cfg;
    cfg = prof_config_default();
    cfg.max_zones = 4;
    ProfFixture f;
    fixture_open(&f, &cfg);
    /* fixture_open already interned two. */
    TEST_ASSERT(prof_zone_id(f.p, "z1") != PROF_ZONE_NONE);
    TEST_ASSERT(prof_zone_id(f.p, "z2") != PROF_ZONE_NONE);
    TEST_ASSERT_EQ(prof_zone_id(f.p, "z3"), PROF_ZONE_NONE, "%llu");
    /* A refusal is not corrupting: the existing ids still resolve. */
    TEST_ASSERT(strcmp(prof_zone_name(f.p, f.z_main), "main_zone") == 0);
    fixture_close(&f);
}

/* ---- records ---- */

TEST(prof_nested_spans_collect) {
    ProfFixture f;
    fixture_open(&f, NULL);
#if PROF_ENABLED
    {
        PROF_ZONE(&f.main_ctx, f.z_main);
        prof_begin(&f.main_ctx, f.z_child, 42);
        prof_end(&f.main_ctx);
        prof_begin(&f.main_ctx, f.z_child, 7);
        prof_end(&f.main_ctx);
    }
    fixture_frame(&f);
    fixture_barrier(&f, 1);

    ProfStats st;
    prof_stats(f.p, &st);
    TEST_ASSERT_EQ(st.records, 9, "%llu"); /* 4 begins, 4 ends, 1 barrier mark */
    TEST_ASSERT_EQ(st.unmatched, 0, "%llu");
    TEST_ASSERT_EQ(st.frames_kept, 1, "%llu");

    fixture_parse_trace(&f);
    TEST_ASSERT_EQ(trace_count_named(&g_trace, "main_zone"), 2, "%llu"); /* the frame's + its own */
    TEST_ASSERT_EQ(trace_count_named(&g_trace, "child_zone"), 2, "%llu");
    /* The frame bracket is one B and one E; the spans are X only. */
    TEST_ASSERT_EQ(trace_count_ph(&g_trace, 'B'), 1, "%llu");
    TEST_ASSERT_EQ(trace_count_ph(&g_trace, 'E'), 1, "%llu");
    TEST_ASSERT_EQ(trace_count_ph(&g_trace, 'X'), 4, "%llu");

    /* `arg` travels with each span, and the nested ones carry their own. */
    u32 seen_42 = 0;
    u32 seen_7 = 0;
    for (u32 i = 0; i < g_trace.count; ++i) {
        const TraceEvent* e = &g_trace.ev[i];
        if (e->ph != 'X' || strcmp(e->name, "child_zone") != 0) continue;
        if (e->arg == 42) ++seen_42;
        if (e->arg == 7) ++seen_7;
    }
    TEST_ASSERT_EQ(seen_42, 1, "%llu");
    TEST_ASSERT_EQ(seen_7, 1, "%llu");
#else
    PROF_ZONE(&f.main_ctx, f.z_main);
    fixture_frame(&f);
    fixture_barrier(&f, 1);
    ProfStats st;
    prof_stats(f.p, &st);
    TEST_ASSERT_EQ(st.records, 0, "%llu");
    TEST_ASSERT_EQ(st.frames_kept, 0, "%llu");
#endif
    fixture_close(&f);
}

TEST(prof_unmatched_end_and_open_spans) {
    ProfFixture f;
    fixture_open(&f, NULL);
#if PROF_ENABLED
    prof_end(&f.main_ctx); /* no begin: dropped and counted */
    prof_begin(&f.main_ctx, f.z_child, 0);
    {
        /* An inner span that is still open at the barrier: the collector
           closes it at the mark instead of losing it. */
        PROF_ZONE(&f.main_ctx, f.z_child);
        fixture_frame(&f);
        fixture_barrier(&f, 1);
    }
    ProfStats st;
    prof_stats(f.p, &st);
    TEST_ASSERT_EQ(st.records, 6, "%llu"); /* stray end, 2 begins, frame begin/end, mark */
    TEST_ASSERT_EQ(st.unmatched, 1, "%llu");
    fixture_parse_trace(&f);
    TEST_ASSERT_EQ(trace_count_named(&g_trace, "main_zone"), 1, "%llu");
    TEST_ASSERT_EQ(trace_count_named(&g_trace, "child_zone"), 2, "%llu");
#endif
    fixture_close(&f);
}

TEST(prof_ring_overflow_drops_whole_records) {
    ProfConfig cfg;
    cfg = prof_config_default();
    cfg.ring_cap = 64;
    ProfFixture f;
    fixture_open(&f, &cfg);
#if PROF_ENABLED
    for (u32 i = 0; i < 100; ++i) {
        prof_begin(&f.main_ctx, f.z_main, i);
        prof_end(&f.main_ctx);
    }
    ProfStats before;
    prof_stats(f.p, &before);
    TEST_ASSERT_MSG(before.dropped > 0, "a 64-record ring held 200 records");
    fixture_barrier(&f, 1);
    ProfStats after;
    prof_stats(f.p, &after);
    /* Whole records only: neither a torn record nor a lost tail. */
    TEST_ASSERT_EQ(after.records, 64, "%llu");
    TEST_ASSERT_EQ(after.unmatched, 0, "%llu");
    fixture_parse_trace(&f);
    TEST_ASSERT_EQ(trace_count_named(&g_trace, "main_zone"), 32, "%llu");
#endif
    fixture_close(&f);
}

TEST(prof_flight_recorder_keeps_last_frames) {
    ProfConfig cfg;
    cfg = prof_config_default();
    cfg.flight_frames = 4;
    ProfFixture f;
    fixture_open(&f, &cfg);
#if PROF_ENABLED
    for (u32 frame = 1; frame <= 10; ++frame) {
        fixture_frame(&f);
        fixture_barrier(&f, frame);
    }
    ProfStats st;
    prof_stats(f.p, &st);
    TEST_ASSERT_EQ(st.frames_kept, 4, "%llu");
    fixture_parse_trace(&f);
    b32 found_7 = 0;
    b32 found_10 = 0;
    b32 found_1 = 0;
    for (u32 i = 0; i < g_trace.count; ++i) {
        if (g_trace.ev[i].ph != 'B') continue;
        if (strcmp(g_trace.ev[i].name, "frame 7") == 0) found_7 = 1;
        if (strcmp(g_trace.ev[i].name, "frame 10") == 0) found_10 = 1;
        if (strcmp(g_trace.ev[i].name, "frame 1") == 0) found_1 = 1;
    }
    TEST_ASSERT(found_7 && found_10 && !found_1);
#endif
    fixture_close(&f);
}

TEST(prof_span_budget_counts_not_stores) {
    ProfConfig cfg;
    cfg = prof_config_default();
    cfg.spans_per_frame = 8;
    ProfFixture f;
    fixture_open(&f, &cfg);
#if PROF_ENABLED
    for (u32 i = 0; i < 19; ++i) {
        prof_begin(&f.main_ctx, f.z_main, i);
        prof_end(&f.main_ctx);
    }
    fixture_frame(&f);
    fixture_barrier(&f, 1);
    ProfStats st;
    prof_stats(f.p, &st);
    TEST_ASSERT_EQ(st.records, 41, "%llu"); /* 20 spans (the frame's is the 20th) + the mark */
    /* The 12 spans past the budget are counted, not stored, and still
       balance: no end is left unmatched. */
    TEST_ASSERT_EQ(st.unmatched, 12, "%llu");
    fixture_parse_trace(&f);
    TEST_ASSERT_EQ(trace_count_named(&g_trace, "main_zone"), 8, "%llu");
#endif
    fixture_close(&f);
}

#if PROF_ENABLED
/* A thread can leave before any frame was collected. Its records must not be
   dropped and must not be filed into a nonexistent frame: the first collect
   after the detach takes them. */
TEST(prof_detach_before_first_collect_keeps_records) {
    ProfFixture f;
    fixture_open(&f, NULL);
    ThreadCtx worker;
    TEST_ASSERT(thread_ctx_init(&worker, 1, 1 << 16, 1 << 16));
    TEST_ASSERT(prof_attach(f.p, &worker));
    prof_begin(&worker, f.z_child, 5);
    prof_end(&worker);
    prof_detach(f.p, &worker); /* no collect has happened yet */
    thread_ctx_destroy(&worker);

    /* The records stayed in the ring; the next barrier takes them. */
    fixture_barrier(&f, 1);
    ProfStats st;
    prof_stats(f.p, &st);
    TEST_ASSERT_EQ(st.records, 3, "%llu"); /* begin, end, main mark */
    TEST_ASSERT_EQ(st.unmatched, 0, "%llu");
    fixture_close(&f);
}
#endif

/* ---- concurrent writers ----
   Compiled only when recording is: in a PROF_ENABLED=0 build the workers
   would write nothing and the test would assert its own premise away. */

#if PROF_ENABLED

#define STRESS_THREADS 4
/* 400 iterations per worker is 880 records and 440 spans: inside the default
   2048-record rings and the 4096-span frame budget, so the test measures the
   concurrent path and not the drop counter (both of which have their own
   tests above). */
#define STRESS_ITERS 400

typedef struct StressWorker {
    ProfFixture* f;
    ThreadCtx    ctx;
    ProfZoneId   zone;
} StressWorker;

static StressWorker g_stress[STRESS_THREADS];

static void stress_fn(void* arg) {
    StressWorker* w = (StressWorker*)arg;
    for (u32 i = 0; i < STRESS_ITERS; ++i) {
        prof_begin(&w->ctx, w->zone, i);
        if (i % 10 == 0) {
            /* A nested span: the per-thread span stack must nest and unwind
               while the writer races nothing but the collector. */
            prof_begin(&w->ctx, w->f->z_child, i);
            prof_end(&w->ctx);
        }
        prof_end(&w->ctx);
    }
}

TEST(prof_concurrent_writers_collect_intact) {
    ProfFixture f;
    fixture_open(&f, NULL);

    Thread* threads[STRESS_THREADS];
    char names[STRESS_THREADS][16];
    for (u32 i = 0; i < STRESS_THREADS; ++i) {
        g_stress[i].f = &f;
        TEST_ASSERT(thread_ctx_init(&g_stress[i].ctx, i + 1, 1 << 20, 1 << 20));
        TEST_ASSERT(prof_attach(f.p, &g_stress[i].ctx));
        mem_copy(names[i], "stress_zone_0", 14);
        names[i][12] = (char)('0' + (int)i);
        g_stress[i].zone = prof_zone_id(f.p, names[i]);
        TEST_ASSERT(g_stress[i].zone != PROF_ZONE_NONE);
        threads[i] = platform_thread_create(stress_fn, &g_stress[i], "prof-stress",
                                            &g_stress[i].ctx);
        TEST_ASSERT(threads[i] != NULL);
    }
    for (u32 i = 0; i < STRESS_THREADS; ++i) platform_thread_join(threads[i]);

    /* Joined, so a mark on each ring needs no synchronization: the writer is
       gone, and the mark is the barrier the collector closes at. */
    for (u32 i = 0; i < STRESS_THREADS; ++i) prof_frame_mark(&g_stress[i].ctx);
    prof_frame_mark(&f.main_ctx);
    prof_collect(f.p, 1);

    ProfStats st;
    prof_stats(f.p, &st);
    TEST_ASSERT_EQ(st.unmatched, 0, "%llu");
    /* Every record was collected and none was dropped: a full ring or a lost
       tail would show in either number. */
    TEST_ASSERT_EQ(st.dropped, 0, "%llu");
    TEST_ASSERT(st.records > 4ull * STRESS_ITERS);
    fixture_parse_trace(&f);
    u64 total = 0;
    for (u32 i = 0; i < STRESS_THREADS; ++i) total += trace_count_named(&g_trace, names[i]);
    TEST_ASSERT(total > 0);
    TEST_ASSERT(trace_count_named(&g_trace, "child_zone") > 0);

    for (u32 i = 0; i < STRESS_THREADS; ++i) {
        prof_detach(f.p, &g_stress[i].ctx);
        thread_ctx_destroy(&g_stress[i].ctx);
    }
    fixture_barrier(&f, 2); /* drain whatever the detach left behind */
    fixture_close(&f);
}

#endif /* PROF_ENABLED */

/* ---- trace and crash dump on disk ---- */

TEST(prof_trace_and_crash_dump_files) {
    ProfFixture f;
    fixture_open(&f, NULL);
    prof_begin(&f.main_ctx, f.z_main, 1);
    prof_end(&f.main_ctx);
    fixture_barrier(&f, 1);

    Str json;
    TEST_ASSERT(prof_trace_write(f.p, &f.alloc, &json));
    TEST_ASSERT(json.len > 0);
    Span out;
    out.ptr = (void*)json.ptr;
    out.len = json.len;
    TEST_ASSERT(platform_fs_write_all((Str)STR_LIT("build/prof_test_trace.json"), out));
    prof_trace_free(&f.alloc, json);

    TEST_ASSERT(prof_crash_dump(f.p, (Str)STR_LIT("build/prof_test_crash.txt")));
    Span back;
    TEST_ASSERT(platform_fs_read_all((Str)STR_LIT("build/prof_test_crash.txt"), &f.alloc, &back));
    /* read_all reserves one byte past the file, so the text can be searched
       as a C string without another allocation. */
    ((char*)back.ptr)[back.len] = '\0';
#if PROF_ENABLED
    TEST_ASSERT(strstr((const char*)back.ptr, "frame 1") != NULL);
    TEST_ASSERT(strstr((const char*)back.ptr, "main_zone") != NULL);
#else
    /* Recording is off: the header is written, the recorder holds nothing. */
    TEST_ASSERT(strstr((const char*)back.ptr, "profiler ticks_per_sec") != NULL);
    TEST_ASSERT(strstr((const char*)back.ptr, "main_zone") == NULL);
#endif
    mem_free(&f.alloc, back.ptr, back.len + 1, 16);
    fixture_close(&f);
}

/* A validator that only ever sees good input proves nothing about the good
   input: it has to reject garbage. */
TEST(trace_validator_rejects_bad_json) {
    static const char* const bad[] = {
        "{\"traceEvents\":[{\"name\":\"a\"}]",       /* unterminated array */
        "{\"traceEvents\":[{\"ph\":\"Z\"}],}",       /* trailing comma */
        "not json",
        "{\"traceEvents\":[{\"ts\":1.5}]}",          /* fractional number */
        "{\"traceEvents\":[{\"name\":\"a\\q\"}]}",   /* unknown escape */
        "{\"traceEvents\":[]} trailing",             /* bytes past the object */
    };
    for (u32 i = 0; i < ARRAY_COUNT(bad); ++i) {
        const Str s = str_from_cstr(bad[i]);
        trace_parse(s, &g_trace);
        TEST_ASSERT_MSG(!g_trace.ok, "the validator accepted bad JSON");
    }
    const Str good = str_from_cstr(
        "{\"traceEvents\":[{\"name\":\"f\\\"q\",\"ph\":\"X\",\"ts\":1,\"dur\":2,\"tid\":3,"
        "\"args\":{\"arg\":4}}],\"profiler\":{\"ticks_per_sec\":5}}");
    trace_parse(good, &g_trace);
    TEST_ASSERT_MSG(g_trace.ok, g_trace.err ? g_trace.err : "valid JSON rejected");
    TEST_ASSERT_EQ(g_trace.count, 1, "%llu");
    TEST_ASSERT_EQ(g_trace.ev[0].ts, 1, "%llu");
    TEST_ASSERT_EQ(g_trace.ev[0].dur, 2, "%llu");
    TEST_ASSERT_EQ(g_trace.ev[0].tid, 3, "%llu");
    TEST_ASSERT_EQ(g_trace.ev[0].arg, 4, "%llu");
    TEST_ASSERT(strcmp(g_trace.ev[0].name, "f\"q") == 0);
}

/* ---- event type registry bounds ---- */

TEST(events_name_and_size_bounds) {
    AllocVmStats vst;
    Allocator a = alloc_vm_create(&vst);
    Events* ev = events_init(&a, NULL);
    TEST_ASSERT(ev != NULL);

    char n64[EVENTS_NAME_MAX + 2];
    for (usize i = 0; i < EVENTS_NAME_MAX; ++i) n64[i] = 'a' + (char)(i % 26);
    n64[EVENTS_NAME_MAX] = '\0';
    TEST_ASSERT(event_register(ev, n64, 0) != NULL);

    char n65[EVENTS_NAME_MAX + 2];
    for (usize i = 0; i <= EVENTS_NAME_MAX; ++i) n65[i] = 'a' + (char)(i % 26);
    n65[EVENTS_NAME_MAX + 1] = '\0';
    TEST_ASSERT(event_register(ev, n65, 0) == NULL);

    TEST_ASSERT(event_register(ev, "huge", (usize)-1 - 7) == NULL);
    TEST_ASSERT(event_register(ev, "huge2", (usize)-1) == NULL);

    events_shutdown(ev);
    TEST_ASSERT_EQ(vst.allocs, vst.frees, "%llu");
}

/* ---- profiler nesting beyond the stored depth ---- */

TEST(prof_nesting_past_stack_depth_stays_balanced) {
    ProfFixture f;
    fixture_open(&f, NULL);
    for (u32 i = 0; i < PROF_STACK_DEPTH + 3; ++i) {
        prof_begin(&f.main_ctx, f.z_main, i);
    }
    for (u32 i = 0; i < PROF_STACK_DEPTH + 3; ++i) prof_end(&f.main_ctx);
    fixture_barrier(&f, 1);
    ProfStats st;
    prof_stats(f.p, &st);
    TEST_ASSERT_EQ(st.unmatched, 3, "%llu"); /* only the overflow begins */
    fixture_parse_trace(&f);
    TEST_ASSERT_EQ(trace_count_named(&g_trace, "main_zone"), PROF_STACK_DEPTH, "%llu");
    fixture_close(&f);
}

/* ---- profiler zone hash collisions are resolved by name ---- */

TEST(prof_zone_hash_collision_keeps_names_distinct) {
    enum { TABLE = 1u << 18, TABLE_MASK = TABLE - 1 };
    static u32 table_h[TABLE];
    static char table_s[TABLE][24];
    char a_name[24];
    char b_name[24];
    b32 found = 0;
    for (u32 i = 0; i < 400000u && !found; ++i) {
        char name[24];
        const int n = snprintf(name, sizeof name, "zone_%u", i);
        if (n <= 0) continue;
        const u32 h = (u32)hash_bytes(name, (usize)n);
        u32 slot = (h * 2654435761u) >> 14 & TABLE_MASK;
        for (;;) {
            if (table_h[slot] == 0) {
                table_h[slot] = h;
                mem_copy(table_s[slot], name, (usize)n + 1);
                break;
            }
            if (table_h[slot] == h && strcmp(table_s[slot], name) != 0) {
                mem_copy(a_name, name, sizeof a_name);
                mem_copy(b_name, table_s[slot], sizeof b_name);
                found = 1;
                break;
            }
            slot = (slot + 1) & TABLE_MASK;
        }
    }
    TEST_ASSERT_MSG(found, "could not find a 32-bit hash collision pair");
    TEST_ASSERT(strcmp(a_name, b_name) != 0);
    TEST_ASSERT_EQ((u32)hash_bytes(a_name, strlen(a_name)),
                   (u32)hash_bytes(b_name, strlen(b_name)), "%llu");

    ProfFixture f;
    fixture_open(&f, NULL);
    const ProfZoneId a = prof_zone_id(f.p, a_name);
    const ProfZoneId b = prof_zone_id(f.p, b_name);
    TEST_ASSERT(a != PROF_ZONE_NONE && b != PROF_ZONE_NONE);
    TEST_ASSERT(a != b);
    TEST_ASSERT(strcmp(prof_zone_name(f.p, a), a_name) == 0);
    TEST_ASSERT(strcmp(prof_zone_name(f.p, b), b_name) == 0);
    fixture_close(&f);
}

void tests_register(TestList* l) {
    TEST_ADD(l, events_name_and_size_bounds);
    TEST_ADD(l, prof_nesting_past_stack_depth_stays_balanced);
    TEST_ADD(l, prof_zone_hash_collision_keeps_names_distinct);
    TEST_ADD(l, prof_noop_paths_record_nothing);
    TEST_ADD(l, prof_zone_ids_intern_and_survive);
    TEST_ADD(l, prof_zone_distinct_names_never_alias);
    TEST_ADD(l, prof_zone_full_table_stays_in_bounds);
    TEST_ADD(l, prof_zone_table_rejects_past_max);
    TEST_ADD(l, prof_nested_spans_collect);
    TEST_ADD(l, prof_unmatched_end_and_open_spans);
    TEST_ADD(l, prof_ring_overflow_drops_whole_records);
    TEST_ADD(l, prof_flight_recorder_keeps_last_frames);
    TEST_ADD(l, prof_span_budget_counts_not_stores);
#if PROF_ENABLED
    TEST_ADD(l, prof_detach_before_first_collect_keeps_records);
    TEST_ADD(l, prof_concurrent_writers_collect_intact);
#endif
    TEST_ADD(l, prof_trace_and_crash_dump_files);
    TEST_ADD(l, trace_validator_rejects_bad_json);
}
