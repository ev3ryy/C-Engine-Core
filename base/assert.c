#include "base/assert.h"

#include <stdio.h>

/* A failed check ends the process, so a direct stdio write is acceptable:
   this is a cold path, never a hot one (CLAUDE.md section 5). */
void assert_fail(const char* expr, const char* file, int line, const char* msg) {
    if (expr != NULL) {
        fprintf(stderr, "assert failed: %s (%s:%d)\n", expr, file, line);
    } else {
        fprintf(stderr, "panic: %s (%s:%d)\n", msg, file, line);
    }
    fflush(stderr);
    TRAP();
}
