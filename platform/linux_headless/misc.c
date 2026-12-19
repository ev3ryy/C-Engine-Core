#define _GNU_SOURCE

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "platform/platform.h"

/* Topology, errors and process init for the headless backend. There is no
   hybrid-core query worth carrying on Linux yet, so efficiency_mask stays 0 and
   jobs treat every core as equal; the platform thread just keeps the CI and
   TSan runs honest. */

static CpuInfo g_cpu;

/* Count CPUs in a sysfs cpulist such as "0-1", "0,8", "0-3,8-11". */
static u32 cpulist_count(const char* s) {
    u32 total = 0;
    while (*s != '\0') {
        while (*s == ' ' || *s == '\t') ++s;
        char* end = NULL;
        const unsigned long a = strtoul(s, &end, 10);
        if (end == s) break;
        s = end;
        unsigned long b = a;
        if (*s == '-') {
            ++s;
            b = strtoul(s, &end, 10);
            if (end == s) break;
            s = end;
        }
        if (b < a) {
            const unsigned long t = a;
            a = b;
            b = t;
        }
        if (b - a + 1 <= 0xFFFFFFFFul) total += (u32)(b - a + 1);
        while (*s == ' ' || *s == '\t') ++s;
        if (*s == ',') ++s;
        else break;
    }
    return total;
}

b32 platform_init(void) {
    if (g_cpu.logical == 0) {
        const long n = sysconf(_SC_NPROCESSORS_ONLN);
        g_cpu.logical = n > 0 ? (u32)n : 1;
        /* _SC_NPROCESSORS_ONLN counts logical CPUs; physical is derived from
           the sibling set of cpu0 in sysfs when it is available. */
        g_cpu.physical = g_cpu.logical;
        FILE* f = fopen("/sys/devices/system/cpu/cpu0/topology/thread_siblings_list", "r");
        if (f != NULL) {
            char line[256];
            if (fgets(line, sizeof line, f) != NULL) {
                const u32 siblings = cpulist_count(line);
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
