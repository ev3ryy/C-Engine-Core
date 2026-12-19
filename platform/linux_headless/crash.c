#include "platform/platform.h"

/* The headless backend exists for TSan and CI, not as a second production
   backend: the crash handler is a Win32 feature. The stubs keep
   the platform facade complete on Linux. */

void platform_crash_install(Str dump_dir) { (void)dump_dir; }
void platform_crash_uninstall(void) {}
void platform_crash_set_dump_hook(PlatformCrashDumpFn fn, void* user) {
    (void)fn;
    (void)user;
}
