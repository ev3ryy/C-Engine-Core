#include <string.h>

#include "base/assert.h"
#include "base/mem.h"
#include "base/str.h"
#include "core/profiler.h"
#include "host/config.h"
#include "host/engine.h"
#include "host/log.h"
#include "host/loop.h"
#include "platform/platform.h"
#include "plugin/plugin.h"

/* The host executable: platform init, config, the optional window, the engine
   subsystems and the loop.

   Layout with a window: the process main thread owns the window and pumps it;
   the engine loop runs on a second thread. A Win32 modal loop during a drag or
   resize blocks the pumping thread, so it must not be the thread that
   simulates. The two sides meet at the portable input ring (pump -> engine)
   and the reverse command channel (engine -> pump). Without --window the loop
   runs on the main thread and the window layer is never touched.

   Plugins: the demo plugin loads from build/<config>/plugins/demo.(dll|so)
   when it exists, or is linked in with --plugins-static. The loop updates it
   and checks for reloads at the frame barrier. */

static volatile u32 g_window_closed; /* pump thread saw the window die */
static volatile u32 g_engine_done;   /* engine thread returned from the loop */

/* The run state, shared by the headless and windowed paths; a stack local in
   main outlives the engine thread's join. */
typedef struct EngineRun {
    LoopConfig    loop;
    u32           max_frames; /* 0 = run until quit */
    LoopCallbacks cb;
    Engine*       engine;
} EngineRun;

static void engine_frame(Engine* e, LoopFrameInfo* info, void* user) {
    (void)e;
    const EngineRun* run = (const EngineRun*)user;
    if (info->frame_index == 0) return; /* skip the clock-read frame */
    if (info->frame_index % 600 == 0) {
        log_msg(LOG_DEBUG, "loop", "frame %llu  dt %llu ns  steps %u  alpha %.3f",
                (unsigned long long)info->frame_index, (unsigned long long)info->dt_var_ns,
                info->steps, (f64)info->alpha);
    }
    if (run->max_frames != 0 && info->frame_index >= run->max_frames) info->quit = 1;
}

/* Profiler collection belongs at the frame barrier, after plugin update and
   reload, so plugin zones of this frame land in this frame's slot. */
static void engine_barrier(Engine* e, const LoopFrameInfo* info, void* user) {
    const EngineRun* run = (const EngineRun*)user;
    if (e != NULL && e->profiler != NULL && run->cb.plugins_ctx != NULL) {
        prof_frame_mark(run->cb.plugins_ctx);
        prof_collect(e->profiler, (u32)info->frame_index + 1);
    }
}

/* Keyboard and mouse in a headless demo host are logged, so `--window` shows
   the whole chain (raw input -> ring -> input phase -> handler) working. */
static void engine_input(Engine* e, const InputEvent* ev, void* user) {
    (void)e;
    (void)user;
    if (ev->kind == INPUT_KEY_DOWN && ev->code == PLAT_KEY_ESCAPE) {
        platform_window_request_quit();
    }
    log_msg(LOG_TRACE, "input", "kind %u dev %u code %u a %d b %d", ev->kind, ev->device,
            ev->code, ev->a, ev->b);
}

static b32 engine_should_quit(void* user) {
    (void)user;
    return __atomic_load_n(&g_window_closed, __ATOMIC_ACQUIRE) != 0;
}

static void engine_thread_fn(void* arg) {
    EngineRun* run = (EngineRun*)arg;
    ThreadCtx* ctx = platform_thread_ctx();
    b32 ev_attached = 0;
    b32 prof_attached = 0;
    run->cb.events = NULL;
    if (ctx != NULL) {
        ev_attached = events_attach_main(run->engine->events, ctx);
        if (ev_attached) {
            run->cb.events = run->engine->events;
            run->cb.plugins_ctx = ctx;
            if (run->engine->profiler != NULL) {
                prof_attached = prof_attach(run->engine->profiler, ctx);
            }
        }
    }
    host_loop_run(run->engine, &run->loop, &run->cb);
    if (ev_attached) {
        /* Deliver anything posted since the last flush before detaching. */
        event_flush(run->engine->events);
        events_detach(run->engine->events, ctx);
    }
    if (prof_attached) prof_detach(run->engine->profiler, ctx);
    __atomic_store_n(&g_engine_done, 1, __ATOMIC_RELEASE);
}

/* The profiler flight recorder is dumped beside the minidump by the platform
   crash handler. platform cannot include core/profiler.h, so the host supplies
   the hook and passes the Engine as its user pointer. */
static void crash_prof_dump(Str path, void* user) {
    Engine* e = (Engine*)user;
    if (e != NULL && e->profiler != NULL) (void)prof_crash_dump(e->profiler, path);
}

/* Per-subsystem allocators: each carries its own tag and a soft budget. The
   report runs at shutdown and the process exits nonzero if any subsystem still
   holds memory or peaked over its budget. */
typedef struct MemSub {
    const char* name;
    usize       budget;
    AllocVmStats stats;
    Allocator    alloc;
} MemSub;

enum {
    MEM_BUDGET_HOST = 1u << 20,
    MEM_BUDGET_EVENTS = 8u << 20,
    MEM_BUDGET_JOBS = 2u << 20,
    MEM_BUDGET_PROF = 8u << 20,
    MEM_BUDGET_PLUGIN = 1u << 20,
};

static void mem_sub_init(MemSub* m, const char* name, usize budget) {
    m->name = name;
    m->budget = budget;
    m->alloc = alloc_vm_create(&m->stats);
    alloc_vm_tag(&m->alloc, name);
}

static b32 mem_sub_report(const MemSub* m) {
    const usize live = m->stats.allocs - m->stats.frees;
    const b32 clean = live == 0 && m->stats.committed == 0;
    const b32 within = m->stats.peak_committed <= m->budget;
    log_msg(clean && within ? LOG_INFO : LOG_ERROR, "alloc",
            "%s (%s): %llu live, %llu peak / %llu budget%s%s", m->name,
            m->stats.tag != NULL ? m->stats.tag : "?", (unsigned long long)live,
            (unsigned long long)m->stats.peak_committed, (unsigned long long)m->budget,
            clean ? "" : " LEAK", within ? "" : " OVER BUDGET");
    return clean && within;
}

/* Loads the demo plugin from the build tree, or registers the statically
   linked desc when --plugins-static built the exe. Returns 0 when there is no
   plugin to run, which is a valid headless host. */
static void engine_load_demo(Engine* e) {
#if defined(HOST_PLUGINS_STATIC)
    /* The static build links plugins/demo/demo.c into the exe; its desc is a
       plain symbol (PLUGIN_STATIC makes the export macro inert). */
    extern PluginDesc* plugin_get_desc(void);
    if (plugin_add_static(e->plugins, plugin_get_desc()) == NULL) {
        log_msg(LOG_WARN, "plugin", "static demo plugin refused");
    }
#else
    /* The plugin sits next to the exe (build/<config>/plugins). build.c runs
       the binary from the repo root, so the path is relative to it; a missing
       file is not an error, it just means no demo plugin. A load failure after
       the file exists is reported by plugin_load itself. */
#if defined(_WIN32)
    const Str path = STR_LIT("build/" BUILD_CONFIG "/plugins/demo.dll");
#else
    const Str path = STR_LIT("build/" BUILD_CONFIG "/plugins/demo.so");
#endif
    if (platform_fs_mtime_ns(path) < 0) {
        log_msg(LOG_INFO, "plugin", "no demo plugin at %.*s", (int)path.len, path.ptr);
    } else {
        (void)plugin_load(e->plugins, path);
    }
#endif
}

static b32 mem_report_all(MemSub* mem, usize count) {
    b32 clean = 1;
    for (usize i = 0; i < count; ++i) {
        if (!mem_sub_report(&mem[i])) clean = 0;
    }
    return clean;
}

int main(int argc, char** argv) {
    LogSink sink;
    sink.fn = log_sink_stderr;
    sink.user = NULL;
    sink.min = LOG_INFO;
    log_init(sink);

    HostConfig cfg = host_config_default();
    const char* err = NULL;
    if (!host_config_parse(&cfg, argc, argv, &err)) {
        log_msg(LOG_ERROR, "config", "%s", err);
        return 2;
    }

    if (!platform_init()) {
        log_msg(LOG_ERROR, "platform", "platform_init failed");
        return 1;
    }

    const CpuInfo cpu = platform_cpu_info();
    log_msg(LOG_INFO, "host", "engine up: %u physical / %u logical cores", cpu.physical,
            cpu.logical);

    /* Per-subsystem vm allocators with their own tags and soft budgets. The
       engine thread gets its own context (scratch and frame arenas): TLS is
       only how external threads find a context, never how the engine's own
       threads carry one. */
    MemSub mem[5];
    mem_sub_init(&mem[0], "host", MEM_BUDGET_HOST);
    mem_sub_init(&mem[1], "events", MEM_BUDGET_EVENTS);
    mem_sub_init(&mem[2], "jobs", MEM_BUDGET_JOBS);
    mem_sub_init(&mem[3], "profiler", MEM_BUDGET_PROF);
    mem_sub_init(&mem[4], "plugins", MEM_BUDGET_PLUGIN);

    ThreadCtx ctx;
    if (!thread_ctx_init(&ctx, 0, 256 * 1024, 64 * 1024)) {
        log_msg(LOG_ERROR, "host", "thread context init failed");
        (void)mem_report_all(mem, ARRAY_COUNT(mem));
        platform_shutdown();
        return 1;
    }

    Engine engine;
    EngineConfig ec;
    mem_zero(&ec, sizeof ec);
    ec.alloc = &mem[0].alloc;
    ec.events_alloc = &mem[1].alloc;
    ec.jobs_alloc = &mem[2].alloc;
    ec.profiler_alloc = &mem[3].alloc;
    ec.plugin_alloc = &mem[4].alloc;
    ec.with_jobs = 0; /* the demo plugin does not submit jobs; the pool is opt-in */
    ec.with_prof = PROF_ENABLED ? 1 : 0; /* the crash hook dumps the recorder when on */
    int rc = 1;
    b32 ctx_destroyed = 0;
    if (!engine_init(&engine, &ec)) {
        log_msg(LOG_ERROR, "host", "engine_init failed");
        goto cleanup_ctx;
    }
    platform_crash_set_dump_hook(crash_prof_dump, &engine);
    platform_crash_install((Str)STR_LIT("build/crash"));
    engine_load_demo(&engine);
    if (!plugin_start_all(engine.plugins)) {
        log_msg(LOG_WARN, "plugin", "a plugin failed to start; it is skipped");
    }

    EngineRun run;
    mem_zero(&run, sizeof run);
    run.loop = cfg.loop;
    run.max_frames = cfg.max_frames;
    run.cb.frame = engine_frame;
    run.cb.barrier = engine_barrier;
    run.cb.user = &run;
    run.cb.events = engine.events;
    run.cb.input = engine_input;
    run.cb.should_quit = NULL;
    run.cb.plugins = engine.plugins;
    run.cb.plugins_ctx = NULL;
    run.engine = &engine;

    const u64 t0 = platform_time_ns();
    b32 ran = 0;

    if (cfg.open_window) {
        const char* title = cfg.title != NULL ? cfg.title : "engine";
        const WindowDesc wd = { str_from_cstr(title), cfg.win_w, cfg.win_h };
        if (!platform_window_create(&wd)) {
            log_msg(LOG_ERROR, "window", "platform_window_create failed");
            goto shutdown;
        }
        log_msg(LOG_INFO, "window", "%ux%u window open", cfg.win_w, cfg.win_h);

        run.cb.should_quit = engine_should_quit;
        Thread* engine_thread = platform_thread_create(engine_thread_fn, &run, "engine", &ctx);
        if (engine_thread == NULL) {
            log_msg(LOG_ERROR, "window", "engine thread creation failed");
            platform_window_destroy();
            goto shutdown;
        }

        /* Pump until the engine is done or the window is gone. A 1 ms cap per
           iteration keeps both quit signals visible promptly while still
           blocking instead of spinning. */
        while (__atomic_load_n(&g_engine_done, __ATOMIC_ACQUIRE) == 0) {
            if (!platform_window_pump_once(1)) {
                /* The user closed the window: the engine polls g_window_closed
                   every frame, so this is how it hears about a close it never
                   initiated. */
                __atomic_store_n(&g_window_closed, 1, __ATOMIC_RELEASE);
                break;
            }
        }
        platform_thread_join(engine_thread);
        platform_window_destroy();
        ran = 1;
    } else {
        /* Headless: the engine loop is the main thread. */
        platform_thread_ctx_set(&ctx);
        if (events_attach_main(engine.events, &ctx)) {
            if (engine.profiler != NULL) (void)prof_attach(engine.profiler, &ctx);
            run.cb.plugins_ctx = &ctx;
        } else {
            log_msg(LOG_ERROR, "events", "main context attach failed");
            run.cb.events = NULL;
        }
        host_loop_run(&engine, &run.loop, &run.cb);
        if (run.cb.events != NULL) {
            event_flush(engine.events);
            events_detach(engine.events, &ctx);
        }
        if (engine.profiler != NULL) prof_detach(engine.profiler, &ctx);
        ran = 1;
    }

    if (ran) {
        const u64 t1 = platform_time_ns();
        log_msg(LOG_INFO, "host", "engine down after %llu ms",
                (unsigned long long)((t1 - t0) / 1000000ull));
    }

shutdown:
    platform_crash_uninstall();
    /* Keep the context installed on the main thread through engine shutdown:
       plugin unload may help the job pool drain with it. */
    platform_thread_ctx_set(&ctx);
    engine_shutdown(&engine);
    platform_thread_ctx_set(NULL);
    thread_ctx_destroy(&ctx);
    ctx_destroyed = 1;

cleanup_ctx:
    if (!ctx_destroyed) thread_ctx_destroy(&ctx);
    rc = mem_report_all(mem, ARRAY_COUNT(mem)) ? 0 : 1;
    platform_shutdown();
    return rc;
}
