#ifndef PLUGIN_SEH_H
#define PLUGIN_SEH_H

#include "base/types.h"

/* Structured-exception isolation for plugin calls (CLAUDE.md section 6, dev
   mode): a plugin that faults marks itself faulted and the host keeps running
   instead of dying with it.

   Only dev builds wrap calls. In release the wrapper is a direct call, because
   an unhandled-exception filter is exactly where a release build wants the
   crash to surface (M9 installs the dump handler there), and because SEH
   costs a frame and a table entry per call site.

   The Windows implementation needs __try/__except, which clang accepts but
   -Wpedantic reports as -Wlanguage-extension-token. CLAUDE.md section 3 allows
   one suppression with an explanation and agreement; this is it, and it is
   scoped to the five functions below rather than added to the build flags, so
   no other code can pick up an extension unnoticed. */

typedef b32 (*SehCallFn)(void* user);

#if defined(_WIN32) && ASSERT_ENABLED

/* Runs fn(user) under __try. Returns its result, or -1 when the call faulted.
   A breakpoint is passed through (EXCEPTION_CONTINUE_SEARCH) so a debugger
   still stops where the code stopped; every other exception is swallowed and
   reported as a fault. */
b32 seh_call(SehCallFn fn, void* user);

#else

/* No SEH: the call runs directly and a fault takes the process down, which is
   the release contract. */
static inline b32 seh_call(SehCallFn fn, void* user) { return fn(user); }

#endif

#endif
