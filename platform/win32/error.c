#include <stdio.h>
#include <windows.h>

#include "platform/platform.h"

/* Win32 error to text. FormatMessage fills a caller buffer; an error with no
   message table entry falls back to its number. */

usize platform_error_text(u32 code, char* buf, usize cap) {
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL,
                             code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buf, (DWORD)cap,
                             NULL);
    if (n == 0) {
        n = (DWORD)snprintf(buf, cap, "Win32 error %u", code);
    }
    /* FormatMessage ends with CRLF; keep the text clean for log lines. */
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) --n;
    if (n < cap) buf[n] = '\0';
    return n;
}

usize platform_error_last(char* buf, usize cap) {
    return platform_error_text((u32)GetLastError(), buf, cap);
}
