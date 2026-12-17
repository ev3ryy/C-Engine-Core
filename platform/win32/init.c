#include "base/assert.h"
#include "platform/platform.h"

/* Process-wide backend initialization. No timer-resolution call: that lives in
   winmm, which is not on the allowed import list (CLAUDE.md section 2). The
   high-resolution waitable timer gives the loop the sub-millisecond sleeps it
   needs without it. */

static b32 g_platform_up;

b32 platform_init(void) {
    if (g_platform_up) return 1;
    g_platform_up = 1;
    platform_time_calibrate();
    (void)platform_cpu_info(); /* walk the topology once, off the hot path */
    return 1;
}

void platform_shutdown(void) { g_platform_up = 0; }
