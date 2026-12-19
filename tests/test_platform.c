#include "platform/platform.h"

#if defined(_WIN32)
#include <windows.h>
#endif

#include "base/allocator.h"
#include "base/mem.h"
#include "base/str.h"
#include "host/config.h"
#include "host/loop.h"
#include "tests/test.h"

/* Test matrix: time monotonicity and calibration tolerance,
   vm reserve/commit/decommit accounting, wait/wake across threads with no lost
   wakeup, fs round-trip over a >260 char UTF-8 path, loop step-limit and clamp
   against a fake clock, topology sanity. */

/* ---- time ---- */

TEST(time_is_monotonic) {
    u64 prev = platform_time_ns();
    for (int i = 0; i < 10000; ++i) {
        const u64 t = platform_time_ns();
        TEST_ASSERT_MSG(t >= prev, "platform_time_ns went backwards");
        prev = t;
    }
}

TEST(time_advances_after_sleep) {
    const u64 t0 = platform_time_ns();
    platform_sleep_ns(2000000); /* 2 ms */
    const u64 t1 = platform_time_ns();
    TEST_ASSERT(t1 > t0);
    /* Coarse lower bound only: timer slack makes an upper bound flaky on CI. */
    TEST_ASSERT(t1 - t0 >= 1000000ull);
}

TEST(time_calibration_is_stable) {
    /* Calibrating twice must not change the clock's behavior; the second
       calibration re-measures the TSC rate or the QPC fallback. */
    const u64 a0 = platform_time_ns();
    platform_time_calibrate();
    const u64 a1 = platform_time_ns();
    TEST_ASSERT(a1 >= a0);

    const u64 b0 = platform_ticks();
    platform_sleep_ns(1000000);
    const u64 b1 = platform_ticks();
    TEST_ASSERT(b1 > b0);
}

/* ---- vm accounting ---- */

TEST(vm_reserve_commit_decommit_accounting) {
    VmRegion r;
    TEST_ASSERT(vm_reserve(&r, 4 * VM_GRANULE));
    TEST_ASSERT_EQ(r.committed, 0, "%llu");

    VmStats st;
    TEST_ASSERT(vm_query(&r, &st));
    TEST_ASSERT_EQ(st.reserved, r.reserve, "%llu");
    TEST_ASSERT_EQ(st.committed, 0, "%llu");

    TEST_ASSERT(vm_commit(&r, 0, VM_GRANULE));
    TEST_ASSERT_EQ(r.committed, VM_GRANULE, "%llu");
    TEST_ASSERT(vm_query(&r, &st));
    TEST_ASSERT_EQ(st.committed, VM_GRANULE, "%llu");

    /* Commit a range that rounds out to the granule. */
    TEST_ASSERT(vm_commit(&r, VM_GRANULE, 1));
    TEST_ASSERT_EQ(r.committed, 2 * VM_GRANULE, "%llu");
    TEST_ASSERT(vm_query(&r, &st));
    TEST_ASSERT_EQ(st.committed, 2 * VM_GRANULE, "%llu");

    /* Decommit the tail: the committed prefix shrinks and the OS agrees. */
    TEST_ASSERT(vm_decommit(&r, VM_GRANULE, VM_GRANULE));
    TEST_ASSERT_EQ(r.committed, VM_GRANULE, "%llu");
    TEST_ASSERT(vm_query(&r, &st));
    TEST_ASSERT_EQ(st.committed, VM_GRANULE, "%llu");

    vm_release(&r);
    TEST_ASSERT(r.base == NULL);
}

TEST(vm_committed_page_is_writable) {
    VmRegion r;
    TEST_ASSERT(vm_reserve(&r, VM_GRANULE));
    TEST_ASSERT(vm_commit(&r, 0, 64));
    volatile u8* p = (volatile u8*)r.base;
    p[0] = 0xAB;
    p[63] = 0xCD;
    TEST_ASSERT_EQ(p[0], 0xAB, "%llu");
    TEST_ASSERT_EQ(p[63], 0xCD, "%llu");
    /* A decommitted page re-commits on demand, as the arena relies on. */
    TEST_ASSERT(vm_decommit(&r, 0, VM_GRANULE));
    TEST_ASSERT(vm_commit(&r, 0, 64));
    TEST_ASSERT_EQ(p[0], (u8)0, "%llu");
    vm_release(&r);
}

/* ---- wait/wake stress ---- */

typedef struct WakeState {
    u32 flag; /* guarded by the wait/wake protocol, not a lock */
    u32 rounds;
    u32 done;
} WakeState;

static void waiter_fn(void* arg) {
    WakeState* w = (WakeState*)arg;
    u32 seen = 0;
    while (seen < w->rounds) {
        /* The canonical loop: load, check, then WaitOnAddress on the value we
           saw. A wake between the load and the wait is impossible because the
           wait compares the value. */
        u32 v = __atomic_load_n(&w->flag, __ATOMIC_SEQ_CST);
        if (v != seen) {
            seen = v;
            continue;
        }
        platform_wait(&w->flag, v, 1000);
    }
    __atomic_store_n(&w->done, 1, __ATOMIC_SEQ_CST);
}

TEST(wait_wake_across_threads) {
    WakeState w;
    w.flag = 0;
    w.rounds = 200;
    w.done = 0;

    Thread* t = platform_thread_create(waiter_fn, &w, "waiter", NULL);
    TEST_ASSERT(t != NULL);
    for (u32 i = 1; i <= w.rounds; ++i) {
        __atomic_store_n(&w.flag, i, __ATOMIC_SEQ_CST);
        platform_wake(&w.flag);
        /* Give the waiter a chance to park between rounds so the wake path is
           actually exercised, not just a fast re-check. */
        if ((i & 7) == 0) platform_sleep_ns(1000000);
    }
    platform_thread_join(t);
    TEST_ASSERT_EQ(__atomic_load_n(&w.done, __ATOMIC_SEQ_CST), 1, "%llu");
}

TEST(wait_timeout_returns) {
    u32 v = 7;
    const u64 t0 = platform_time_ns();
    platform_wait(&v, v, 5); /* nothing will wake it: must time out */
    const u64 t1 = platform_time_ns();
    /* A real 5 ms wait must actually elapse; an immediate return is wrong. */
    TEST_ASSERT_MSG(t1 - t0 >= 1000000ull, "a 5 ms timed wait returned immediately");
    TEST_ASSERT(v == 7);
}

/* ---- fs round-trip over a long UTF-8 path ---- */

static Str make_long_path(char* buf, usize cap) {
    /* >260 chars, mixing ASCII and a multibyte sequence: the Windows layer
       must go through the \\?\ form. Placed under build/ so the test cleans
       up after itself. */
    char* p = buf;
    p += snprintf(p, (size_t)(cap - (usize)(p - buf)), "%s", "build/fs_test/");
    for (int i = 0; i < 12; ++i) {
        p += snprintf(p, (size_t)(cap - (usize)(p - buf)), "dir_%02d_long_name_segment/", i);
    }
    p += snprintf(p, (size_t)(cap - (usize)(p - buf)), "файл_test.bin");
    Str s;
    s.ptr = buf;
    s.len = (usize)(p - buf);
    return s;
}

TEST(fs_roundtrip_long_utf8_path) {
    char buf[1024];
    const Str path = make_long_path(buf, sizeof buf);
    TEST_ASSERT(path.len > 260);

    /* Create the directory chain the long path needs, up to and including the
       last component before the file name. The trailing slash marks where the
       file name starts, so it is skipped. */
    char dir_buf[1024];
    mem_copy(dir_buf, path.ptr, path.len);
    usize last_slash = 0;
    for (usize i = 0; i < path.len; ++i) {
        if (dir_buf[i] == '/') last_slash = i;
    }
    TEST_ASSERT(last_slash > 0);
    for (usize i = 1; i < last_slash; ++i) {
        if (dir_buf[i] != '/') continue;
        Str part;
        part.ptr = dir_buf;
        part.len = i;
        platform_fs_mkdir(part);
    }
    Str deepest_dir;
    deepest_dir.ptr = dir_buf;
    deepest_dir.len = last_slash;
    TEST_ASSERT(platform_fs_mkdir(deepest_dir));

    const u8 payload[] = { 0x00, 0x11, 0x22, 0x7f, 0xff, 'e', 'n', 'g', 'i', 'n', 'e' };
    Span data;
    data.ptr = (void*)payload;
    data.len = sizeof payload;
    TEST_ASSERT(platform_fs_write_all(path, data));

    AllocVmStats vst;
    Allocator a = alloc_vm_create(&vst);
    Allocator* heap_like = &a;
    Span back;
    TEST_ASSERT(platform_fs_read_all(path, heap_like, &back));
    TEST_ASSERT_EQ(back.len, sizeof payload, "%llu");
    TEST_ASSERT_EQ(memcmp(back.ptr, payload, sizeof payload), 0, "%lld");
    mem_free(heap_like, back.ptr, back.len + 1, 16);
    TEST_ASSERT(alloc_vm_report(heap_like));

    const i64 mt = platform_fs_mtime_ns(path);
    TEST_ASSERT(mt > 0);
}

TEST(fs_missing_path_is_reported) {
    Span out;
    AllocVmStats vst;
    Allocator a = alloc_vm_create(&vst);
    TEST_ASSERT(!platform_fs_read_all((Str)STR_LIT("build/definitely_missing_file.bin"), &a, &out));
    TEST_ASSERT_EQ(platform_fs_mtime_ns((Str)STR_LIT("build/definitely_missing_file.bin")), -1,
                   "%lld");
}

/* ---- loop step limit, clamp, alpha (a fake clock drives the pure part) ---- */

TEST(loop_fixed_step_accumulates) {
    LoopConfig cfg = loop_config_default();
    cfg.fixed_step_ns = 1000000;

    LoopStepState s = host_loop_step(0, 500000, &cfg);
    TEST_ASSERT_EQ(s.steps, 0, "%llu");
    TEST_ASSERT_EQ(s.acc_ns, 500000, "%llu");

    s = host_loop_step(s.acc_ns, 500000, &cfg);
    TEST_ASSERT_EQ(s.steps, 1, "%llu");
    TEST_ASSERT_EQ(s.acc_ns, 0, "%llu");

    s = host_loop_step(s.acc_ns, 2500000, &cfg);
    TEST_ASSERT_EQ(s.steps, 2, "%llu");
    TEST_ASSERT_EQ(s.acc_ns, 500000, "%llu");
}

TEST(loop_step_limit_drops_backlog) {
    LoopConfig cfg = loop_config_default();
    cfg.fixed_step_ns = 1000000;
    cfg.max_steps = 3;

    const LoopStepState s = host_loop_step(0, 10000000, &cfg);
    TEST_ASSERT_EQ(s.steps, cfg.max_steps, "%llu");
    TEST_ASSERT_EQ(s.dropped, 1, "%llu");
    TEST_ASSERT(s.acc_ns < cfg.fixed_step_ns);
}

TEST(loop_dt_clamp) {
    LoopConfig cfg = loop_config_default();
    cfg.fixed_step_ns = 1000000;
    cfg.max_steps = 100;
    cfg.max_dt_ns = 5000000;

    /* 60 s after a debugger pause simulates 5 ms, not 60 s. */
    const LoopStepState s = host_loop_step(0, 60000000000ull, &cfg);
    TEST_ASSERT_EQ(s.clamped, 1, "%llu");
    TEST_ASSERT_EQ(s.steps, 5, "%llu");
}

TEST(loop_alpha_in_unit_interval) {
    LoopConfig cfg = loop_config_default();
    TEST_ASSERT(host_loop_alpha(0, cfg.fixed_step_ns) == 0.0f);
    const f32 mid = host_loop_alpha(cfg.fixed_step_ns / 2, cfg.fixed_step_ns);
    TEST_ASSERT(mid > 0.49f && mid < 0.51f);
    TEST_ASSERT(host_loop_alpha(cfg.fixed_step_ns - 1, cfg.fixed_step_ns) < 1.0f);
    TEST_ASSERT(host_loop_alpha(5, 0) == 0.0f);
}

/* ---- config parsing ---- */

TEST(config_defaults_and_parse) {
    HostConfig cfg = host_config_default();
    TEST_ASSERT_EQ(cfg.loop.fixed_step_ns, 1000000, "%llu");
    TEST_ASSERT_EQ(cfg.loop.max_steps, 5, "%llu");

    char* argv[] = { (char*)"engine", (char*)"--frames=12", (char*)"--step-ns=2000000",
                     (char*)"--max-steps=9", (char*)"--max-dt-ns=100000000" };
    const char* err = NULL;
    TEST_ASSERT(host_config_parse(&cfg, 5, argv, &err));
    TEST_ASSERT_EQ(cfg.max_frames, 12, "%llu");
    TEST_ASSERT_EQ(cfg.loop.fixed_step_ns, 2000000, "%llu");
    TEST_ASSERT_EQ(cfg.loop.max_steps, 9, "%llu");
    TEST_ASSERT_EQ(cfg.loop.max_dt_ns, 100000000, "%llu");

    /* window pieces are off by default and parse independently of the
       timing knobs (a headless CI run must never inherit a window). */
    TEST_ASSERT(cfg.open_window == 0);
    char* win[] = { (char*)"engine", (char*)"--window", (char*)"--width=640",
                    (char*)"--height=480", (char*)"--title=smoke" };
    TEST_ASSERT(host_config_parse(&cfg, 5, win, &err));
    TEST_ASSERT(cfg.open_window == 1);
    TEST_ASSERT_EQ(cfg.win_w, 640, "%llu");
    TEST_ASSERT_EQ(cfg.win_h, 480, "%llu");
    TEST_ASSERT_EQ((i64)strlen(cfg.title), 5, "%lld");
}

TEST(config_rejects_bad_values) {
    HostConfig cfg = host_config_default();
    const char* err = NULL;
    const char* bad_sets[][2] = {
        { "--step-ns=0", NULL },
        { "--nonsense=1", NULL },
        { "--width=0", NULL },
        { "--height=0", NULL },
        { "--frames=-1", NULL },
        { "--frames=4294967296", NULL },
        { "--width=4294967297", NULL },
        { "--max-steps=4294967296", NULL },
        { "--step-ns=99999999999999999999", NULL },
    };
    for (usize i = 0; i < ARRAY_COUNT(bad_sets); ++i) {
        char* argv[] = { (char*)"engine", (char*)bad_sets[i][0] };
        TEST_ASSERT_MSG(!host_config_parse(&cfg, 2, argv, &err), bad_sets[i][0]);
    }
}

/* ---- topology ---- */

TEST(topology_is_sane) {
    const CpuInfo cpu = platform_cpu_info();
    TEST_ASSERT(cpu.logical >= 1);
    TEST_ASSERT(cpu.physical >= 1);
    TEST_ASSERT(cpu.physical <= cpu.logical);
    /* The efficiency mask must only name logical CPUs that exist. */
    if (cpu.logical >= 64) {
        TEST_ASSERT(1);
    } else {
        const u64 valid = ((u64)1 << cpu.logical) - 1;
        TEST_ASSERT_EQ(cpu.efficiency_mask & ~valid, 0, "%llu");
    }
}

/* ---- ThreadCtx ---- */

static void ctx_probe_fn(void* arg) {
    ThreadCtx* expect = (ThreadCtx*)arg;
    /* The harness cannot longjmp across threads, so the probe records what it
       saw and the test asserts on it after the join. */
    if (platform_thread_ctx() != expect) {
        expect->worker_id = 0xFFFFFFFFu;
        return;
    }
    expect->worker_id = 99;
}

TEST(thread_ctx_init_and_install) {
    ThreadCtx ctx;
    TEST_ASSERT(thread_ctx_init(&ctx, 3, 64 * 1024, 64 * 1024));
    TEST_ASSERT_EQ(ctx.worker_id, 3, "%llu");
    TEST_ASSERT(ctx.prof == NULL);
    TEST_ASSERT_EQ((usize)&ctx % CACHE_LINE, 0, "%llu");

    void* p = frame_alloc(&ctx.frame, 64, 8);
    TEST_ASSERT(p != NULL);
    frame_reset(&ctx.frame);

    Thread* t = platform_thread_create(ctx_probe_fn, &ctx, "ctx-probe", &ctx);
    TEST_ASSERT(t != NULL);
    platform_thread_join(t);
    TEST_ASSERT_EQ(ctx.worker_id, 99, "%llu");

    thread_ctx_destroy(&ctx);
}

/* ---- crash handler ---- */

#if defined(_WIN32)
#if defined(__has_feature)
#if __has_feature(undefined_behavior_sanitizer) && !__has_feature(address_sanitizer)
#define TEST_CRASH_RAISE 1
#endif
#endif

static void crash_test_hook(Str path, void* user) {
    (void)user;
    const Str marker = STR_LIT("platform crash hook ran\n");
    Span data;
    data.ptr = (void*)marker.ptr;
    data.len = marker.len;
    (void)platform_fs_write_all(path, data);
}

/* Reachable only through --crash: the child installs the handler and takes a
   deliberate access violation. The parent checks both files the filter wrote. */
TEST(crash_handler_dump_body) {
    platform_crash_install((Str)STR_LIT("build/crash_test"));
    platform_crash_set_dump_hook(crash_test_hook, NULL);
#if defined(TEST_CRASH_RAISE)
    /* The UBSan-only build instruments the null store itself (null check before
       the access). Raise the same access-violation exception so the unhandled
       filter receives it; the ASan+UBSan test build takes the real null store
       below with ASan's SEGV handler turned off for the child only. */
    RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, NULL);
#else
    volatile u32* bad = NULL;
    *bad = 1;
#endif
    TEST_ASSERT(0);
}

TEST(crash_handler_produces_dump_in_child) {
#if defined(TEST_CRASH_RAISE)
    /* The UBSan-only build pulls the ASan dynamic runtime in without the ASan
       instrumentation that reads ASAN_OPTIONS; its exception handler wins over
       SetUnhandledExceptionFilter. The ASan+UBSan `test` build and the plain
       debug build run the real check; this configuration is compile-only. */
    printf("      (skipped: UBSan-only runtime owns exceptions)\n");
    return;
#else
    TEST_ASSERT(platform_fs_mkdir((Str)STR_LIT("build/crash_test")));
    (void)platform_fs_delete((Str)STR_LIT("build/crash_test/" PLATFORM_CRASH_DUMP_FILE));
    (void)platform_fs_delete((Str)STR_LIT("build/crash_test/" PLATFORM_CRASH_TEXT_FILE));

    /* ASan's own access-violation handler would swallow the AV before the
       platform filter sees it; only the child turns it off, its instrumentation
       still runs. */
    TEST_ASSERT(test_child_expect_abort_env("crash_handler_dump_body", "ASAN_OPTIONS",
                                             "handle_segv=0"));

    AllocVmStats vst;
    Allocator a = alloc_vm_create(&vst);
    Span dmp;
    TEST_ASSERT(platform_fs_read_all(
        (Str)STR_LIT("build/crash_test/" PLATFORM_CRASH_DUMP_FILE), &a, &dmp));
    TEST_ASSERT(dmp.len > 4);
    TEST_ASSERT_EQ(memcmp(dmp.ptr, "MDMP", 4), 0, "%lld");
    mem_free(&a, dmp.ptr, dmp.len + 1, 16);

    Span txt;
    TEST_ASSERT(platform_fs_read_all(
        (Str)STR_LIT("build/crash_test/" PLATFORM_CRASH_TEXT_FILE), &a, &txt));
    TEST_ASSERT(txt.len >= 24);
    TEST_ASSERT_EQ(memcmp(txt.ptr, "platform crash hook ran\n", 24), 0, "%lld");
    mem_free(&a, txt.ptr, txt.len + 1, 16);
    TEST_ASSERT(alloc_vm_report(&a));
#endif
}
#else
TEST(crash_handler_install_is_inert_headless) {
    platform_crash_install((Str)STR_LIT("build/crash_test"));
    platform_crash_set_dump_hook(NULL, NULL);
    platform_crash_uninstall();
}
#endif

void tests_register(TestList* l) {
    TEST_ADD(l, time_is_monotonic);
    TEST_ADD(l, time_advances_after_sleep);
    TEST_ADD(l, time_calibration_is_stable);
    TEST_ADD(l, vm_reserve_commit_decommit_accounting);
    TEST_ADD(l, vm_committed_page_is_writable);
    TEST_ADD(l, wait_wake_across_threads);
    TEST_ADD(l, wait_timeout_returns);
    TEST_ADD(l, fs_roundtrip_long_utf8_path);
    TEST_ADD(l, fs_missing_path_is_reported);
    TEST_ADD(l, loop_fixed_step_accumulates);
    TEST_ADD(l, loop_step_limit_drops_backlog);
    TEST_ADD(l, loop_dt_clamp);
    TEST_ADD(l, loop_alpha_in_unit_interval);
    TEST_ADD(l, config_defaults_and_parse);
    TEST_ADD(l, config_rejects_bad_values);
    TEST_ADD(l, topology_is_sane);
    TEST_ADD(l, thread_ctx_init_and_install);
#if defined(_WIN32)
    TEST_ADD_CRASH(l, crash_handler_dump_body);
    TEST_ADD(l, crash_handler_produces_dump_in_child);
#else
    TEST_ADD(l, crash_handler_install_is_inert_headless);
#endif
}
