#include <string.h>

#include "base/assert.h"
#include "base/str.h"
#include "host/config.h"
#include "host/log.h"
#include "host/loop.h"
#include "platform/platform.h"

/* The host executable: platform init, config, the window (M7), the headless
   loop and a clean shutdown. Until M8 there are no plugins, so the frame
   callback only logs a heartbeat and honors --frames.

   Layout with a window (ARCHITECTURE section 2): the process main thread owns
   the window and pumps it; the engine loop runs on a second thread. A Win32
   modal loop during a drag or resize blocks the pumping thread, so it must not
   be the thread that simulates. The two sides meet at the portable input ring
   (pump -> engine) and the reverse command channel (engine -> pump). Without
   --window the loop runs on the main thread as before and the window layer is
   never touched. */

static volatile u32 g_window_closed; /* pump thread saw the window die */
static volatile u32 g_engine_done;   /* engine thread returned from the loop */

/* The run state, shared by the headless and windowed paths; a stack local in
   main outlives the engine thread's join. */
typedef struct EngineRun {
    LoopConfig    loop;
    u32           max_frames; /* 0 = run until quit */
    LoopCallbacks cb;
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
   the whole chain (raw input -> ring -> input phase -> handler) working before
   there is a game to consume it in M8. */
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
    host_loop_run(NULL, &run->loop, &run->cb);
    __atomic_store_n(&g_engine_done, 1, __ATOMIC_RELEASE);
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

    EngineRun run;
    run.loop = cfg.loop;
    run.max_frames = cfg.max_frames;
    run.cb.frame = engine_frame;
    run.cb.user = &run;
    run.cb.events = NULL; /* no bus until there are plugins that post to one (M8) */
    run.cb.input = engine_input;
    run.cb.should_quit = NULL;

    /* The engine thread gets its own context (scratch and frame arenas): TLS is
       only how external threads find a context, never how the engine's own
       threads carry one (CLAUDE.md section 5). */
    ThreadCtx ctx;
    const b32 ctx_ok = thread_ctx_init(&ctx, 0, 256 * 1024, 64 * 1024);

    const u64 t0 = platform_time_ns();

    if (cfg.open_window) {
        const char* title = cfg.title != NULL ? cfg.title : "engine";
        const WindowDesc wd = { str_from_cstr(title), cfg.win_w, cfg.win_h };
        if (!platform_window_create(&wd)) {
            log_msg(LOG_ERROR, "window", "platform_window_create failed");
            if (ctx_ok) thread_ctx_destroy(&ctx);
            platform_shutdown();
            return 1;
        }
        log_msg(LOG_INFO, "window", "%ux%u window open", cfg.win_w, cfg.win_h);

        run.cb.should_quit = engine_should_quit;
        Thread* engine = platform_thread_create(engine_thread_fn, &run, "engine",
                                                ctx_ok ? &ctx : NULL);
        if (engine == NULL) {
            log_msg(LOG_ERROR, "window", "engine thread creation failed");
            if (ctx_ok) thread_ctx_destroy(&ctx);
            platform_window_destroy();
            platform_shutdown();
            return 1;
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
        platform_thread_join(engine);
        platform_window_destroy();
    } else {
        /* Headless: the engine loop is the main thread (and the events bus'
           frame thread, when M8 installs one). */
        if (ctx_ok) platform_thread_ctx_set(&ctx);
        host_loop_run(NULL, &run.loop, &run.cb);
    }

    const u64 t1 = platform_time_ns();
    log_msg(LOG_INFO, "host", "engine down after %llu ms",
            (unsigned long long)((t1 - t0) / 1000000ull));
    if (ctx_ok) thread_ctx_destroy(&ctx);
    platform_shutdown();
    return 0;
}
