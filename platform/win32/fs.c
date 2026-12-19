#include <windows.h>

#include "base/assert.h"
#include "base/compiler.h"
#include "base/mem.h"
#include "base/str.h"
#include "platform/platform.h"

/* Filesystem. Paths arrive as UTF-8 (CLAUDE.md section 5) and convert to
   UTF-16 here, at the boundary, using the \\?\ long-path form so the 260-char
   MAX_PATH limit does not apply (ROADMAP M2 tests cover a >260 char path). */

#define FS_MAX_PATH_CHARS 32768

typedef struct WidePath {
    wchar_t buf[FS_MAX_PATH_CHARS];
    usize len; /* in wchar_t, excluding the NUL */
} WidePath;

/* Relative paths are made absolute: the \\?\ prefix disables all Win32 path
   normalization, which includes resolving against the current directory. */
static b32 fs_to_wide(Str path, WidePath* out) {
    if (path.len == 0 || path.len >= 16000) return 0;
    wchar_t rel[FS_MAX_PATH_CHARS];
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.ptr, (int)path.len, rel,
                                      (int)ARRAY_COUNT(rel) - 1);
    if (n <= 0) return 0;
    /* With an explicit length MultiByteToWideChar does not terminate, and the
       next calls take a NUL-terminated string: terminate here or they read
       stack garbage past the path. */
    rel[n] = L'\0';

    /* The \\?\ prefix disables every form of path normalization, including the
       forward-slash translation the plain Win32 calls do, so normalize here:
       the engine treats '/' as the separator on every platform. */
    for (int i = 0; i < n; ++i) {
        if (rel[i] == L'/') rel[i] = L'\\';
    }

    if (n >= 3 && rel[1] == L':' && (rel[2] == L'\\' || rel[2] == L'/')) {
        out->buf[0] = L'\\';
        out->buf[1] = L'\\';
        out->buf[2] = L'?';
        out->buf[3] = L'\\';
        mem_copy(out->buf + 4, rel, (usize)n * sizeof(wchar_t));
        out->len = (usize)n + 4;
    } else {
        /* Not absolute: let the OS resolve it against the process directory,
           then prefix. GetFullPathNameW is still a boundary operation. */
        wchar_t full[FS_MAX_PATH_CHARS];
        const DWORD m = GetFullPathNameW(rel, (DWORD)ARRAY_COUNT(full), full, NULL);
        if (m == 0 || m >= ARRAY_COUNT(full)) return 0;
        out->buf[0] = L'\\';
        out->buf[1] = L'\\';
        out->buf[2] = L'?';
        out->buf[3] = L'\\';
        mem_copy(out->buf + 4, full, (usize)m * sizeof(wchar_t));
        out->len = (usize)m + 4;
    }
    out->buf[out->len] = L'\0';
    return 1;
}

b32 platform_fs_read_all(Str path, Allocator* a, Span* out) {
    ASSERT(a != NULL && out != NULL);
    out->ptr = NULL;
    out->len = 0;

    WidePath wp;
    if (!fs_to_wide(path, &wp)) return 0;

    HANDLE h = CreateFileW(wp.buf, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;

    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || (u64)size.QuadPart > 0x7fffffff) {
        CloseHandle(h);
        return 0;
    }
    /* One read byte beyond the size tells a caller the file grew mid-read. */
    const usize cap = (usize)size.QuadPart;
    void* buf = mem_alloc(a, cap + 1, 16);
    if (buf == NULL) {
        CloseHandle(h);
        return 0;
    }
    usize got = 0;
    while (got <= cap) {
        DWORD n = 0;
        if (!ReadFile(h, (u8*)buf + got, (DWORD)(cap + 1 - got), &n, NULL)) {
            mem_free(a, buf, cap + 1, 16);
            CloseHandle(h);
            return 0;
        }
        if (n == 0) break;
        got += n;
    }
    CloseHandle(h);

    /* A file appended to while it was read is truncated to the size reported
       at open, so out->len always equals the size the caller can trust. */
    if (got > cap) got = cap;
    out->ptr = buf;
    out->len = got;
    return 1;
}

b32 platform_fs_write_all(Str path, Span data) {
    WidePath wp;
    if (!fs_to_wide(path, &wp)) return 0;

    HANDLE h = CreateFileW(wp.buf, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;

    const u8* p = (const u8*)data.ptr;
    usize left = data.len;
    b32 ok = 1;
    while (left > 0) {
        DWORD n = 0;
        const DWORD chunk = left > 0x40000000u ? 0x40000000u : (DWORD)left;
        if (!WriteFile(h, p, chunk, &n, NULL) || n == 0) {
            ok = 0;
            break;
        }
        p += n;
        left -= n;
    }
    CloseHandle(h);
    return ok;
}

b32 platform_fs_mkdir(Str path) {
    WidePath wp;
    if (!fs_to_wide(path, &wp)) return 0;
    if (CreateDirectoryW(wp.buf, NULL)) return 1;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

b32 platform_fs_copy(Str src, Str dst) {
    WidePath a;
    WidePath b;
    if (!fs_to_wide(src, &a) || !fs_to_wide(dst, &b)) return 0;
    /* CopyFileW replaces an existing destination (bFailIfExists = FALSE), which
       is what a reload wants: the unique name is fresh anyway. */
    return CopyFileW(a.buf, b.buf, FALSE) != 0;
}

b32 platform_fs_delete(Str path) {
    WidePath wp;
    if (!fs_to_wide(path, &wp)) return 0;
    return DeleteFileW(wp.buf) != 0;
}

i64 platform_fs_mtime_ns(Str path) {
    WidePath wp;
    if (!fs_to_wide(path, &wp)) return -1;
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(wp.buf, GetFileExInfoStandard, &d)) return -1;
    if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return -1;
    /* FILETIME counts 100 ns intervals since 1601-01-01. Scaling that straight
       to nanoseconds overflows i64, and no other backend would match it, so
       convert to Unix-epoch nanoseconds: the contract is a comparable stamp,
       not a calendar date. */
    const u64 t = ((u64)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
    const u64 epoch_delta_100ns = 116444736000000000ull; /* 1601-01-01 -> 1970-01-01 */
    if (t < epoch_delta_100ns) return 0;
    return (i64)((t - epoch_delta_100ns) * 100ull);
}
