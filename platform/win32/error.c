#include <stdio.h>
#include <windows.h>

#include "platform/platform.h"

/* Win32 error to UTF-8 text. FormatMessageW avoids depending on the ANSI code
   page, which is not UTF-8 on every supported Windows version. An error with
   no message table entry falls back to its number. */

usize platform_error_text(u32 code, char* buf, usize cap) {
    if (buf == NULL || cap == 0) return 0;
    buf[0] = '\0';
    if (cap == 1) return 0;

    wchar_t wbuf[512];
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code,
                             MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), wbuf,
                             (DWORD)(sizeof wbuf / sizeof wbuf[0]), NULL);
    while (n > 0 && (wbuf[n - 1] == L'\n' || wbuf[n - 1] == L'\r')) --n;
    if (n == 0) {
        const int r = snprintf(buf, cap, "Win32 error %u", code);
        if (r < 0) {
            buf[0] = '\0';
            return 0;
        }
        const usize used = (usize)r < cap ? (usize)r : cap - 1;
        return used;
    }

    const int u = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)n, buf, (int)(cap - 1), NULL, NULL);
    if (u <= 0) {
        buf[0] = '\0';
        return 0;
    }
    buf[(usize)u] = '\0';
    return (usize)u;
}

usize platform_error_last(char* buf, usize cap) {
    return platform_error_text((u32)GetLastError(), buf, cap);
}
