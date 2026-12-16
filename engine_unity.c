/* The core is one unity translation unit: every module's .c is included here
   in dependency order, base first (CLAUDE.md section 3). */

#include "base/assert.c"
#include "base/array.c"
#include "base/hashmap.c"
#include "base/str.c"
