/* The core is one unity translation unit: every module's .c is included here
   in dependency order, base first (CLAUDE.md section 3).

   Base and alloc are portable; the platform backend is chosen at build time.
   platform/thread_ctx.c is portable too (it is alloc types), so it lives with
   the platform group. */

#include "base/assert.c"
#include "base/array.c"
#include "base/hashmap.c"
#include "base/str.c"

#include "alloc/alloc.c"
#include "alloc/arena.c"
#include "alloc/debug.c"
#include "alloc/frame.c"
#include "alloc/pool.c"
#include "alloc/scratch.c"
#include "alloc/tlsf.c"

#include "platform/thread_ctx.c"
#include "platform/input.c"

#if defined(_WIN32)
#include "platform/win32/dll.c"
#include "platform/win32/error.c"
#include "platform/win32/fs.c"
#include "platform/win32/init.c"
#include "platform/win32/sync.c"
#include "platform/win32/thread.c"
#include "platform/win32/time.c"
#include "platform/win32/topology.c"
#include "platform/win32/vm.c"
#include "platform/win32/window.c"
#else
#include "platform/linux_headless/dll.c"
#include "platform/linux_headless/fs.c"
#include "platform/linux_headless/misc.c"
#include "platform/linux_headless/sync.c"
#include "platform/linux_headless/thread.c"
#include "platform/linux_headless/time.c"
#include "platform/linux_headless/vm.c"
#include "platform/linux_headless/window.c"
#endif

/* core/ sits above platform and below host (ROADMAP appendix A). */
#include "core/profiler.c"
#include "core/slotmap.c"
#include "core/events.c"

/* jobs/ sits next to core: same layer, needs platform's threads and wait/wake
   (ROADMAP M5). counter.c before jobs.c because jobs.c queues continuations. */
#include "jobs/counter.c"
#include "jobs/jobs.c"
#include "jobs/parallel_for.c"

/* plugin/ sits above jobs and core, below host (ROADMAP appendix A). seh.c is
   the dev-only SEH wrapper (CLAUDE.md section 5). */
#include "plugin/services.c"
#include "plugin/seh.c"
#include "plugin/plugin.c"

#include "host/config.c"
#include "host/log.c"
#include "host/engine.c"
#include "host/loop.c"
