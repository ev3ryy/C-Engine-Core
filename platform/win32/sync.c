#include <windows.h>

#include "base/assert.h"
#include "base/compiler.h"
#include "platform/platform.h"

/* One wait/wake primitive for the whole engine (CLAUDE.md section 5):
   WaitOnAddress/WakeByAddress. Spurious wakeups are part of the contract, so
   callers loop on the value; this layer adds none of its own. */

void platform_wait(u32* addr, u32 expected, u32 timeout_ms) {
    ASSERT(addr != NULL);
    const DWORD ms = timeout_ms == PLATFORM_WAIT_INFINITE ? INFINITE : (DWORD)timeout_ms;
    /* A failure here is a lost wake risk, not an error to report: the caller
       re-checks the value and sees it already changed (or times out late). */
    WaitOnAddress(addr, &expected, sizeof expected, ms);
}

void platform_wake(u32* addr) {
    ASSERT(addr != NULL);
    /* Wake all: a lost wakeup costs a timeout, waking too many only costs a
       re-check. Sleeping counts are not tracked here; M5's parker rooms that. */
    WakeByAddressAll(addr);
}
