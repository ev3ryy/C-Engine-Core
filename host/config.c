#include "host/config.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* Defaults for the fixed step, step limit and dt clamp. */

LoopConfig loop_config_default(void) {
    LoopConfig c;
    c.fixed_step_ns = 1000000ull; /* 1 ms */
    c.max_steps = 5;
    c.max_dt_ns = 250000000ull; /* 250 ms */
    return c;
}

HostConfig host_config_default(void) {
    HostConfig c;
    c.loop = loop_config_default();
    c.max_frames = 0;
    c.open_window = 0;
    c.win_w = 1280;
    c.win_h = 720;
    c.title = NULL;
    return c;
}

static b32 parse_u64(const char* s, u64* out) {
    if (s == NULL || s[0] == '\0') return 0;
    /* Reject signs: strtoull accepts "-1" as a huge unsigned value. */
    if (s[0] == '-' || s[0] == '+') return 0;
    char buf[32];
    const usize n = strlen(s);
    if (n >= sizeof buf) return 0;
    for (usize i = 0; i < n; ++i) {
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    memcpy(buf, s, n + 1);
    char* end = NULL;
    errno = 0;
    const unsigned long long v = strtoull(buf, &end, 10);
    if (errno == ERANGE || end == buf || end == NULL || *end != '\0') return 0;
    *out = (u64)v;
    return 1;
}

static b32 parse_u32(const char* s, u32* out) {
    u64 v = 0;
    if (!parse_u64(s, &v) || v > 0xFFFFFFFFull) return 0;
    *out = (u32)v;
    return 1;
}

b32 host_config_parse(HostConfig* cfg, int argc, char** argv, const char** err) {
    static const char* const k_usage =
        "options: --frames=N --step-ns=N --max-steps=N --max-dt-ns=N";
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (strncmp(a, "--frames=", 9) == 0) {
            if (!parse_u32(a + 9, &cfg->max_frames)) {
                *err = "bad --frames value";
                return 0;
            }
        } else if (strncmp(a, "--step-ns=", 10) == 0) {
            if (!parse_u64(a + 10, &cfg->loop.fixed_step_ns) ||
                cfg->loop.fixed_step_ns == 0) {
                *err = "bad --step-ns value (a fixed step must be nonzero)";
                return 0;
            }
        } else if (strncmp(a, "--max-steps=", 12) == 0) {
            if (!parse_u32(a + 12, &cfg->loop.max_steps) || cfg->loop.max_steps == 0) {
                *err = "bad --max-steps value (must be at least 1)";
                return 0;
            }
        } else if (strncmp(a, "--max-dt-ns=", 12) == 0) {
            if (!parse_u64(a + 12, &cfg->loop.max_dt_ns)) {
                *err = "bad --max-dt-ns value";
                return 0;
            }
        } else if (strcmp(a, "--window") == 0) {
            cfg->open_window = 1;
        } else if (strncmp(a, "--width=", 8) == 0) {
            if (!parse_u32(a + 8, &cfg->win_w) || cfg->win_w == 0) {
                *err = "bad --width value (a window must be at least 1 px wide)";
                return 0;
            }
        } else if (strncmp(a, "--height=", 9) == 0) {
            if (!parse_u32(a + 9, &cfg->win_h) || cfg->win_h == 0) {
                *err = "bad --height value (a window must be at least 1 px tall)";
                return 0;
            }
        } else if (strncmp(a, "--title=", 8) == 0) {
            cfg->title = a + 8;
        } else {
            *err = k_usage;
            return 0;
        }
    }
    return 1;
}
