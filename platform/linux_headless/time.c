#define _GNU_SOURCE

#include <errno.h>
#include <sched.h>
#include <time.h>

#include "base/assert.h"
#include "platform/platform.h"

/* CLOCK_MONOTONIC for wall time; there is no invariant-TSC equivalent to
   calibrate on the headless backend, so platform_ticks is the same clock in
   nanoseconds. Sleep uses clock_nanosleep on CLOCK_MONOTONIC so a wall-clock
   adjustment cannot stretch a sleep. */

static b32 g_calibrated;

void platform_time_calibrate(void) { g_calibrated = 1; }

static u64 clock_ns(clockid_t id) {
    struct timespec ts;
    ASSERT(clock_gettime(id, &ts) == 0);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

u64 platform_time_ns(void) {
    if (!g_calibrated) platform_time_calibrate();
    return clock_ns(CLOCK_MONOTONIC);
}

u64 platform_ticks(void) { return platform_time_ns(); }

void platform_sleep_ns(u64 ns) {
    if (ns == 0) {
        sched_yield();
        return;
    }
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    /* EINTR retries with the remainder; the loop only ever sleeps short. */
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &ts) == EINTR) {
    }
}

void platform_yield(void) { sched_yield(); }
