#ifndef HOST_CONFIG_H
#define HOST_CONFIG_H

#include "base/types.h"

/* Host configuration: a small POD struct with defaults, overridden from
   the command line. No file format yet — M2's loop only needs the timing
   knobs, and a config file is a feature nobody has asked for (CLAUDE.md
   section 1: if a feature is not needed now, do not write it). */

typedef struct LoopConfig {
    u64 fixed_step_ns; /* default 1 ms */
    u32 max_steps;     /* default 5: never simulate more than this per frame */
    u64 max_dt_ns;     /* default 250 ms: clamp after a debugger pause */
} LoopConfig;

typedef struct HostConfig {
    LoopConfig loop;
    u32        max_frames; /* 0 = run until quit */
    /* M7. Headless by default: CI and `build test` never open a window. */
    b32        open_window;
    u32        win_w;
    u32        win_h;
    const char* title; /* borrowed from argv; NULL means "engine" */
} HostConfig;

LoopConfig loop_config_default(void);
HostConfig host_config_default(void);

/* Parses "--key=value" pairs into cfg; returns 0 on an unknown key or a bad
   value, with *err pointing at a static message. argv[0] (the exe) is not
   passed here. */
b32 host_config_parse(HostConfig* cfg, int argc, char** argv, const char** err);

#endif
