#include <string.h>

#include "base/assert.h"
#include "base/str.h"
#include "host/config.h"
#include "host/engine.h"
#include "host/log.h"
#include "host/loop.h"
#include "platform/platform.h"
#include "plugin/plugin.h"

/* The host executable: platform init, config, the window (M7), the engine
   subsystems (M8) and the loop.

   Layout with a window (ARCHITECTURE section 2): the process main thread owns
   the window and pumps it; the engine loop runs on a second thread. A Win32
   modal loop during a drag or resize blocks the pumping thread, so it must not
   be the thread that simulates. The two sides meet at the portable input ring
   (pump -> engine) and the reverse command channel (engine -> pump). Without
   --window the loop runs on the main thread as before and the window layer is
   never touched.

   Plugins (M8): the demo plugin loads from build/<config>/plugins/demo.dll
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
        log_msg(LOG_INFO, "loop", "frame %llu  dt %llu ns  steps %u  alpha %.3f",
                (unsigned long long)info->frame_index, (unsigned long long)info->dt_var_ns,
                info->steps, (f64)info->alpha);
    }
    if (run->max_frames != 0 && info->frame_index >= run->max_frames) info->quit = 1;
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
    host_loop_run(run->engine, &run->loop, &run->cb);
    __atomic_store_n(&g_engine_done, 1, __ATOMIC_RELEASE);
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
    /* The DLL sits next to the exe (build/<config>/plugins/demo.dll). build.c
       runs the binary from the repo root, so the path is relative to it; a
       missing file is not an error, it just means no demo plugin. */
    const Str path = STR_LIT("build/" BUILD_CONFIG "/plugins/demo.dll");
    if (plugin_load(e->plugins, path) == NULL) {
        log_msg(LOG_INFO, "plugin", "no demo plugin at %.*s", (int)path.len, path.ptr);
    }
#endif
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

    /* The host's allocator: a vm-backed heap for the subsystems that outlive a
       frame. The engine thread gets its own context (scratch and frame
       arenas): TLS is only how external threads find a context, never how the
       engine's own threads carry one (CLAUDE.md section 5). */
    AllocVmStats vst;
    Allocator alloc = alloc_vm_create(&vst);
    alloc_vm_tag(&alloc, "host");

    Engine engine;
    EngineConfig ec;
    ec.alloc = &alloc;
    ec.with_jobs = 0;  /* the demo plugin does not submit jobs; the pool is opt-in */
    ec.with_prof = 0;  /* and it does not use zones yet */
    if (!engine_init(&engine, &ec)) {
        log_msg(LOG_ERROR, "host", "engine_init failed");
        platform_shutdown();
        return 1;
    }
    engine_load_demo(&engine);
    if (!plugin_start_all(engine.plugins)) {
        log_msg(LOG_WARN, "plugin", "a plugin failed to start; it is skipped");
    }

    EngineRun run;
    run.loop = cfg.loop;
    run.max_frames = cfg.max_frames;
    run.cb.frame = engine_frame;
    run.cb.user = &run;
    run.cb.events = engine.events;
    run.cb.input = engine_input;
    run.cb.should_quit = NULL;
    run.cb.plugins = engine.plugins;
    run.cb.plugins_ctx = NULL;
    run.engine = &engine;

    ThreadCtx ctx;
    const b32 ctx_ok = thread_ctx_init(&ctx, 0, 256 * 1024, 64 * 1024);
    if (ctx_ok) {
        /* The bus delivers on the thread that attached as its main; that is
           the thread the loop runs on, so attach here and detach below. */
        events_attach_main(engine.events, &ctx);
        run.cb.plugins_ctx = &ctx;
    }

    const u64 t0 = platform_time_ns();

    if (cfg.open_window) {
        const char* title = cfg.title != NULL ? cfg.title : "engine";
        const WindowDesc wd = { str_from_cstr(title), cfg.win_w, cfg.win_h };
        if (!platform_window_create(&wd)) {
            log_msg(LOG_ERROR, "window", "platform_window_create failed");
            goto shutdown;
        }
        log_msg(LOG_INFO, "window", "%ux%u window open", cfg.win_w, cfg.win_h);

        run.cb.should_quit = engine_should_quit;
        Thread* engine_thread = platform_thread_create(engine_thread_fn, &run, "engine",
                                                       ctx_ok ? &ctx : NULL);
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
    } else {
        /* Headless: the engine loop is the main thread. */
        if (ctx_ok) platform_thread_ctx_set(&ctx);
        host_loop_run(&engine, &run.loop, &run.cb);
    }

    const u64 t1 = platform_time_ns();
    log_msg(LOG_INFO, "host", "engine down after %llu ms",
            (unsigned long long)((t1 - t0) / 1000000ull));

shutdown:
    if (ctx_ok) {
        events_detach(engine.events, &ctx);
        thread_ctx_destroy(&ctx);
    }
    engine_shutdown(&engine);
    platform_shutdown();
    return 0;
}
