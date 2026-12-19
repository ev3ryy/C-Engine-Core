#include "plugin/seh.h"

#if defined(_WIN32) && ASSERT_ENABLED

#include <windows.h>

#include "base/assert.h"

/* The one place in the tree that uses SEH (CLAUDE.md section 5: SEH only in
   plugin call wrappers, dev mode). plugin/seh.h explains the pragma. */

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wlanguage-extension-token"

b32 seh_call(SehCallFn fn, void* user) {
    ASSERT(fn != NULL);
    __try {
        return fn(user);
    } __except (GetExceptionCode() == EXCEPTION_BREAKPOINT ? EXCEPTION_CONTINUE_SEARCH
                                                           : EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

#pragma clang diagnostic pop

#else

/* The header's inline direct call is the whole implementation; this TU exists
   so the unity build has one symbol to include on every platform. */
typedef int seh_unused_t;

#endif
