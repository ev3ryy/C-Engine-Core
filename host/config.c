#include "host/config.h"

#include <stdlib.h>
#include <string.h>

/* Defaults from ARCHITECTURE section 2 (fixed step, step limit, dt clamp). */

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

static u64 parse_u64(const char* s, b32* ok) {
    if (s == NULL || s[0] == '\0') {
        *ok = 0;
        return 0;
    }
    char buf[32];
    const usize n = strlen(s);
    if (n >= sizeof buf) {
        *ok = 0;
        return 0;
    }
    memcpy(buf, s, n + 1);
    char* end = NULL;
    const unsigned long long v = strtoull(buf, &end, 10);
    if (end == buf || end == NULL || *end != '\0') {
        *ok = 0;
        return 0;
    }
    *ok = 1;
    return (u64)v;
}

b32 host_config_parse(HostConfig* cfg, int argc, char** argv, const char** err) {
    static const char* const k_usage =
        "options: --frames=N --step-ns=N --max-steps=N --max-dt-ns=N";
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (strncmp(a, "--frames=", 9) == 0) {
            b32 ok;
            cfg->max_frames = (u32)parse_u64(a + 9, &ok);
            if (!ok) {
                *err = "bad --frames value";
                return 0;
            }
        } else if (strncmp(a, "--step-ns=", 10) == 0) {
            b32 ok;
            cfg->loop.fixed_step_ns = parse_u64(a + 10, &ok);
            if (!ok || cfg->loop.fixed_step_ns == 0) {
                *err = "bad --step-ns value (a fixed step must be nonzero)";
                return 0;
            }
        } else if (strncmp(a, "--max-steps=", 12) == 0) {
            b32 ok;
            cfg->loop.max_steps = (u32)parse_u64(a + 12, &ok);
            if (!ok || cfg->loop.max_steps == 0) {
                *err = "bad --max-steps value (must be at least 1)";
                return 0;
            }
        } else if (strncmp(a, "--max-dt-ns=", 12) == 0) {
            b32 ok;
            cfg->loop.max_dt_ns = parse_u64(a + 12, &ok);
            if (!ok) {
                *err = "bad --max-dt-ns value";
                return 0;
            }
        } else if (strcmp(a, "--window") == 0) {
            cfg->open_window = 1;
        } else if (strncmp(a, "--width=", 8) == 0) {
            b32 ok;
            cfg->win_w = (u32)parse_u64(a + 8, &ok);
            if (!ok || cfg->win_w == 0) {
                *err = "bad --width value (a window must be at least 1 px wide)";
                return 0;
            }
        } else if (strncmp(a, "--height=", 9) == 0) {
            b32 ok;
            cfg->win_h = (u32)parse_u64(a + 9, &ok);
            if (!ok || cfg->win_h == 0) {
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
