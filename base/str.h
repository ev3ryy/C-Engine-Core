#ifndef BASE_STR_H
#define BASE_STR_H

#include "base/types.h"

Str str_from_cstr(const char* cstr);
Str str_from_parts(const char* ptr, usize len);

b32 str_eq(Str a, Str b);
u64 str_hash(Str s);

/* Validation only, no decoding: rejects overlong forms, surrogates, code
   points above U+10FFFF and truncated sequences (UTF-8 everywhere inside the
   core, CLAUDE.md section 5). */
b32 str_is_utf8(Str s);

#endif
