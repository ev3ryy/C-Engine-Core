#include <string.h>

#include "base/assert.h"
#include "host/config.h"
#include "host/log.h"
#include "host/loop.h"
#include "platform/platform.h"

/* The host executable: platform init, config, the headless loop and a clean
   shutdown. Until M8 there are no plugins, so the frame callback only logs a
   heartbeat and honors --frames. */

static void engine_frame(Engine* e, LoopFrameInfo* info, void* user) {
    (void)e;
    (void)user;
    if (info->frame_index == 0) return; /* skip the clock-read frame */
    if (info->frame_index % 600 == 0) {
        log_msg(LOG_INFO, "loop", "frame %llu  dt %llu ns  steps %u  alpha %.3f",
                (unsigned long long)info->frame_index, (unsigned long long)info->dt_var_ns,
                info->steps, (f64)info->alpha);
    }
}

typedef struct RunLimit {
    u32 max_frames;
} RunLimit;

static void engine_frame_limited(Engine* e, LoopFrameInfo* info, void* user) {
    const RunLimit* lim = (const RunLimit*)user;
    engine_frame(e, info, NULL);
    if (lim->max_frames != 0 && info->frame_index >= lim->max_frames) info->quit = 1;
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

    RunLimit lim;
    lim.max_frames = cfg.max_frames;

    LoopCallbacks cb;
    cb.frame = engine_frame_limited;
    cb.user = &lim;
    cb.events = NULL; /* no bus until there are plugins that post to one (M8) */

    const u64 t0 = platform_time_ns();
    host_loop_run(NULL, &cfg.loop, &cb);
    const u64 t1 = platform_time_ns();

    log_msg(LOG_INFO, "host", "engine down after %llu ms",
            (unsigned long long)((t1 - t0) / 1000000ull));

    platform_shutdown();
    return 0;
}
