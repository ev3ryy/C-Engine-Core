#define _GNU_SOURCE

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "platform/platform.h"

/* Topology, errors and process init for the headless backend. There is no
   hybrid-core query worth carrying on Linux yet, so efficiency_mask stays 0 and
   jobs (M5) treat every core as equal; the platform thread just keeps the CI
   and TSan runs honest. */

static CpuInfo g_cpu;

b32 platform_init(void) {
    if (g_cpu.logical == 0) {
        const long n = sysconf(_SC_NPROCESSORS_ONLN);
        g_cpu.logical = n > 0 ? (u32)n : 1;
        /* _SC_NPROCESSORS_ONLN counts logical CPUs; physical is read from
           sysfs where it is available, capped at the CPUID count otherwise. */
        g_cpu.physical = g_cpu.logical;
        FILE* f = fopen("/sys/devices/system/cpu/cpu0/topology/thread_siblings_list", "r");
        if (f != NULL) {
            char line[256];
            if (fgets(line, sizeof line, f) != NULL) {
                u32 siblings = 1;
                for (const char* p = line; *p != '\0'; ++p) {
                    if (*p == ',') ++siblings;
                }
                if (siblings > 0) g_cpu.physical = g_cpu.logical / siblings;
                if (g_cpu.physical == 0) g_cpu.physical = 1;
            }
            fclose(f);
        }
        g_cpu.efficiency_mask = 0;
    }
    platform_time_calibrate();
    return 1;
}

void platform_shutdown(void) {}

CpuInfo platform_cpu_info(void) {
    if (g_cpu.logical == 0) platform_init();
    return g_cpu;
}

usize platform_error_text(u32 code, char* buf, usize cap) {
    /* strerror's result is thread-local in glibc; copy it out immediately. */
    const char* msg = strerror((int)code);
    if (msg == NULL) msg = "unknown error";
    const usize n = strlen(msg);
    if (cap == 0) return 0;
    const usize copy = n < cap - 1 ? n : cap - 1;
    mem_copy(buf, msg, copy);
    buf[copy] = '\0';
    return copy;
}

usize platform_error_last(char* buf, usize cap) {
    return platform_error_text((u32)errno, buf, cap);
}
