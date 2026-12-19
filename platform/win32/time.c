#include <windows.h>

#include "base/assert.h"
#include "base/compiler.h"
#include "platform/platform.h"

/* Time: integer nanoseconds only. QPC is the reference clock; TSC backs
   platform_ticks only when the CPU states it is invariant, because a
   non-invariant TSC runs at different rates per core on some hybrid parts.
   Detection, never a guess. */

typedef struct TimeState {
    u64 qpc_freq;
    u64 tsc_per_sec; /* 0 until calibrated; measured, not assumed */
    b32 tsc_invariant;
} TimeState;

static TimeState g_time; /* written by platform_time_calibrate before first read */

static void time_ensure(void) {
    if (g_time.qpc_freq == 0) platform_time_calibrate();
}

void platform_time_calibrate(void) {
    LARGE_INTEGER f;
    VERIFY(QueryPerformanceFrequency(&f));
    g_time.qpc_freq = (u64)f.QuadPart;
    g_time.tsc_invariant = 0;
    g_time.tsc_per_sec = 0;

    u32 regs[4];
    cpu_cpuid(0x80000000u, 0, regs);
    if (regs[0] < 0x80000007u) return; /* no feature leaf: QPC only */

    cpu_cpuid(0x80000007u, 0, regs);
    if ((regs[3] & (1u << 8)) == 0) return; /* EDX bit 8: invariant TSC */
    g_time.tsc_invariant = 1;

    /* Measure the rate rather than trusting CPUID leaf 0x15/0x16: hypervisors
       commonly report those as zero. Busy-wait ~2 ms by QPC; we are measuring
       ticks, so sleeping would not do. */
    LARGE_INTEGER a;
    LARGE_INTEGER b;
    QueryPerformanceCounter(&a);
    const u64 t0 = cpu_rdtsc();
    const u64 want = (u64)a.QuadPart + g_time.qpc_freq / 500u;
    do {
        QueryPerformanceCounter(&b);
    } while ((u64)b.QuadPart < want);
    const u64 t1 = cpu_rdtsc();

    const u64 elapsed_qpc = (u64)(b.QuadPart - a.QuadPart);
    if (elapsed_qpc == 0 || t1 <= t0) {
        g_time.tsc_invariant = 0;
        return;
    }
    const u64 elapsed_ns = mul_div_u64(elapsed_qpc, 1000000000ull, g_time.qpc_freq);
    if (elapsed_ns == 0) {
        g_time.tsc_invariant = 0;
        return;
    }
    g_time.tsc_per_sec = mul_div_u64(t1 - t0, 1000000000ull, elapsed_ns);
}

u64 platform_time_ns(void) {
    time_ensure();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return mul_div_u64((u64)c.QuadPart, 1000000000ull, g_time.qpc_freq);
}

u64 platform_ticks(void) {
    time_ensure();
    if (g_time.tsc_invariant) return cpu_rdtsc();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (u64)c.QuadPart;
}

/* The high-resolution waitable timer when the OS grants it; Sleep(1) is the
   coarse fallback. The timer is per call: a shared process timer lets one
   thread's SetWaitableTimer reset another's wait. The loop's pacing spins the
   last ~200 us itself, so this only has to be accurate to about a millisecond. */
void platform_sleep_ns(u64 ns) {
    if (ns == 0) {
        SwitchToThread();
        return;
    }
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    if (timer != NULL) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(ns / 100ull); /* negative: relative, 100 ns units */
        if (due.QuadPart == 0) due.QuadPart = -1;
        const b32 armed = SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE) != 0;
        if (armed) WaitForSingleObject(timer, INFINITE);
        CloseHandle(timer);
        if (armed) return;
    }
    Sleep((DWORD)(ns < 1000000ull ? 1 : ns / 1000000ull));
}

void platform_yield(void) { SwitchToThread(); }
