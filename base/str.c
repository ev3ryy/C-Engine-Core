#include "base/str.h"

#include <string.h>

#include "base/hash.h"

Str str_from_cstr(const char* cstr) {
    Str s = { cstr, cstr ? strlen(cstr) : 0 };
    return s;
}

Str str_from_parts(const char* ptr, usize len) {
    Str s = { ptr, len };
    return s;
}

b32 str_eq(Str a, Str b) {
    if (a.len != b.len) return 0;
    if (a.len == 0) return 1;
    return memcmp(a.ptr, b.ptr, a.len) == 0;
}

u64 str_hash(Str s) {
    return hash_bytes(s.ptr, s.len);
}

b32 str_is_utf8(Str s) {
    const u8* p = (const u8*)s.ptr;
    usize i = 0;
    while (i < s.len) {
        u8 c = p[i];
        if (c < 0x80) {
            ++i;
            continue;
        }

        usize extra;
        u32 cp;
        if ((c & 0xe0) == 0xc0) {
            extra = 1;
            cp = c & 0x1f;
        } else if ((c & 0xf0) == 0xe0) {
            extra = 2;
            cp = c & 0x0f;
        } else if ((c & 0xf8) == 0xf0) {
            extra = 3;
            cp = c & 0x07;
        } else {
            return 0; /* continuation byte or 0xf8..0xff as a lead */
        }

        if (i + extra >= s.len) return 0; /* truncated sequence */
        for (usize k = 1; k <= extra; ++k) {
            u8 cc = p[i + k];
            if ((cc & 0xc0) != 0x80) return 0;
            cp = (cp << 6) | (cc & 0x3f);
        }

        if (extra == 1 && cp < 0x80) return 0;       /* overlong */
        if (extra == 2 && cp < 0x800) return 0;      /* overlong */
        if (extra == 3 && cp < 0x10000) return 0;    /* overlong */
        if (cp > 0x10ffff) return 0;
        if (cp >= 0xd800 && cp <= 0xdfff) return 0;  /* surrogate half */
        i += extra + 1;
    }
    return 1;
}
