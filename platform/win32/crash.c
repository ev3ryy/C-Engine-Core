#include <windows.h>
#include <dbghelp.h>

#include <string.h>

#include "base/mem.h"
#include "platform/platform.h"

/* Unhandled-exception filter and minidump writer.

   dbghelp.dll is loaded with LoadLibrary and its MiniDumpWriteDump resolved at
   install time, never in the handler and never linked. The filter itself
   allocates nothing and takes no lock: paths are converted to UTF-16 up front,
   the file is opened with CreateFileW, and the optional profiler hook writes
   its stack buffer through platform_fs_write_all. The engine is the process
   crash-policy owner; installing swaps the previous filter and uninstall
   restores it. */

typedef BOOL (WINAPI *MiniDumpWriteDumpFn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                           PMINIDUMP_EXCEPTION_INFORMATION,
                                           PMINIDUMP_USER_STREAM_INFORMATION,
                                           PMINIDUMP_CALLBACK_INFORMATION);

typedef struct CrashState {
    b32 installed;
    LPTOP_LEVEL_EXCEPTION_FILTER prev;
    HMODULE dbghelp;
    MiniDumpWriteDumpFn mini_dump;
    PlatformCrashDumpFn hook;
    void* hook_user;
    wchar_t dmp_path[32768];
    char text_path[1024];
    Str text_str;
    volatile LONG writing;
} CrashState;

static CrashState g_crash;

static b32 crash_join_path(Str dir, const char* name, char* out, usize cap) {
    if (dir.len == 0 || dir.len >= cap) return 0;
    const usize n = strlen(name);
    if (dir.len + 1 + n >= cap) return 0;
    mem_copy(out, dir.ptr, dir.len);
    out[dir.len] = '/';
    mem_copy(out + dir.len + 1, name, n);
    out[dir.len + 1 + n] = '\0';
    return 1;
}

/* Install-time conversion to the extended \\?\ form, so the minidump path
   obeys the same long-path rules as the filesystem layer. */
static b32 crash_to_wide(const char* path, wchar_t* out, int cap) {
    wchar_t rel[32768];
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, rel,
                                      (int)(sizeof rel / sizeof rel[0]));
    if (n <= 0) return 0;
    for (int i = 0; i < n - 1; ++i) {
        if (rel[i] == L'/') rel[i] = L'\\';
    }
    wchar_t full[32768];
    const DWORD m = GetFullPathNameW(rel, (DWORD)(sizeof full / sizeof full[0]), full, NULL);
    if (m == 0 || m >= sizeof full / sizeof full[0]) return 0;
    if ((usize)m + 4 >= (usize)cap) return 0;
    if (full[0] == L'\\' && full[1] == L'\\') {
        /* UNC: \\server\... -> \\?\UNC\server\... */
        if ((usize)m + 8 >= (usize)cap) return 0;
        out[0] = L'\\'; out[1] = L'\\'; out[2] = L'?'; out[3] = L'\\';
        out[4] = L'U'; out[5] = L'N'; out[6] = L'C'; out[7] = L'\\';
        mem_copy(out + 8, full + 2, ((usize)m - 2) * sizeof(wchar_t));
        out[(usize)m + 6] = L'\0';
        return 1;
    }
    out[0] = L'\\'; out[1] = L'\\'; out[2] = L'?'; out[3] = L'\\';
    mem_copy(out + 4, full, (usize)m * sizeof(wchar_t));
    out[(usize)m + 4] = L'\0';
    return 1;
}

static void crash_load_dbghelp(void) {
    HMODULE m = LoadLibraryW(L"dbghelp.dll");
    if (m == NULL) return;
    FARPROC p = GetProcAddress(m, "MiniDumpWriteDump");
    if (p == NULL) {
        FreeLibrary(m);
        return;
    }
    MiniDumpWriteDumpFn fn = NULL;
    mem_copy(&fn, &p, sizeof fn);
    g_crash.dbghelp = m;
    g_crash.mini_dump = fn;
}

static void crash_write_minidump(EXCEPTION_POINTERS* info) {
    if (g_crash.mini_dump == NULL) return;
    HANDLE h = CreateFileW(g_crash.dmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    MINIDUMP_EXCEPTION_INFORMATION mei;
    mei.ThreadId = GetCurrentThreadId();
    mei.ExceptionPointers = info;
    mei.ClientPointers = FALSE;
    (void)g_crash.mini_dump(GetCurrentProcess(), GetCurrentProcessId(), h,
                            (MINIDUMP_TYPE)(MiniDumpNormal | MiniDumpWithThreadInfo),
                            info != NULL ? &mei : NULL, NULL, NULL);
    CloseHandle(h);
}

static LONG CALLBACK crash_filter(EXCEPTION_POINTERS* info) {
    /* A fault inside the handler must not recurse forever. */
    if (InterlockedExchange(&g_crash.writing, 1) != 0) return EXCEPTION_EXECUTE_HANDLER;
    /* The small text dump first: if MiniDumpWriteDump fails in the crashed
       process, the profiler tail has already reached disk. */
    if (g_crash.hook != NULL) g_crash.hook(g_crash.text_str, g_crash.hook_user);
    crash_write_minidump(info);
    /* Terminate the process with the unhandled exception; there is no state
       worth resuming from after an access violation. */
    return EXCEPTION_EXECUTE_HANDLER;
}

void platform_crash_install(Str dump_dir) {
    if (g_crash.installed) return;
    const PlatformCrashDumpFn hook = g_crash.hook;
    void* hook_user = g_crash.hook_user;
    mem_zero(&g_crash, sizeof g_crash);
    g_crash.hook = hook;
    g_crash.hook_user = hook_user;

    char dmp_path[1024];
    if (!crash_join_path(dump_dir, PLATFORM_CRASH_DUMP_FILE, dmp_path, sizeof dmp_path)) return;
    if (!crash_join_path(dump_dir, PLATFORM_CRASH_TEXT_FILE, g_crash.text_path,
                         sizeof g_crash.text_path)) {
        return;
    }
    if (!crash_to_wide(dmp_path, g_crash.dmp_path,
                       (int)(sizeof g_crash.dmp_path / sizeof(wchar_t)))) {
        return;
    }
    g_crash.text_str.ptr = g_crash.text_path;
    g_crash.text_str.len = strlen(g_crash.text_path);

    (void)platform_fs_mkdir(dump_dir);
    crash_load_dbghelp();
    g_crash.prev = SetUnhandledExceptionFilter(crash_filter);
    g_crash.installed = 1;
}

void platform_crash_uninstall(void) {
    if (!g_crash.installed) return;
    SetUnhandledExceptionFilter(g_crash.prev);
    if (g_crash.dbghelp != NULL) FreeLibrary(g_crash.dbghelp);
    g_crash.installed = 0;
    g_crash.dbghelp = NULL;
    g_crash.mini_dump = NULL;
    g_crash.prev = NULL;
    g_crash.hook = NULL;
    g_crash.hook_user = NULL;
}

void platform_crash_set_dump_hook(PlatformCrashDumpFn fn, void* user) {
    g_crash.hook = fn;
    g_crash.hook_user = user;
}
