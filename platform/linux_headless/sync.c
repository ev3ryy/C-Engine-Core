#define _GNU_SOURCE

#include <errno.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "base/assert.h"
#include "platform/platform.h"

/* The futex pair under platform_wait/wake. The value is read atomically so the
   compare in the kernel and the load here agree; spurious wakeups are allowed
   by contract, so a timeout is reported to the caller as just a return. */

static long futex(u32* addr, int op, u32 val, const struct timespec* ts) {
    return syscall(SYS_futex, addr, op, val, ts, NULL, 0);
}

void platform_wait(u32* addr, u32 expected, u32 timeout_ms) {
    ASSERT(addr != NULL);
    struct timespec ts;
    struct timespec* tsp = NULL;
    if (timeout_ms != PLATFORM_WAIT_INFINITE) {
        ts.tv_sec = (time_t)(timeout_ms / 1000u);
        ts.tv_nsec = (long)(timeout_ms % 1000u) * 1000000L;
        tsp = &ts;
    }
    /* Two instructions, not a loop: glibc's own pthread waits retry EINTR
       outside the futex call, and so do we — the caller re-checks anyway. */
    futex(addr, FUTEX_WAIT_PRIVATE, expected, tsp);
}

void platform_wake(u32* addr) {
    ASSERT(addr != NULL);
    futex(addr, FUTEX_WAKE_PRIVATE, 0x7fffffff, NULL);
}
