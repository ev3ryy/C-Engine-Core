#include <windows.h>

#include "base/assert.h"
#include "base/compiler.h"
#include "platform/platform.h"

/* Dynamic libraries, loaded by path (plugins live next to the exe, not on
   PATH) with the isolated loader flags: a plugin must not pick up a DLL from
   the application directory that happens to share a name with a system one. */

struct Module {
    HMODULE handle;
};

Module* platform_dll_load(Str path_utf8) {
    if (path_utf8.len == 0 || path_utf8.len >= 32000) return NULL;
    wchar_t w[32768];
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path_utf8.ptr,
                                      (int)path_utf8.len, w, (int)ARRAY_COUNT(w) - 1);
    if (n <= 0) return NULL;
    w[n] = L'\0'; /* explicit-length conversion does not terminate */

    /* LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR requires a fully qualified path, so a
       relative one ("build/test/plugins/demo.dll", which is how the host and
       the tests name their plugins) is resolved first. The engine treats '/'
       as the separator everywhere; the plain Win32 call does not translate it
       under the \\?\ rules, so normalize here. */
    for (int i = 0; i < n; ++i) {
        if (w[i] == L'/') w[i] = L'\\';
    }
    wchar_t full[32768];
    const DWORD m = GetFullPathNameW(w, (DWORD)ARRAY_COUNT(full), full, NULL);
    if (m == 0 || m >= ARRAY_COUNT(full)) return NULL;

    /* Use the extended form so the DLL layer accepts the same long paths as
       the filesystem layer, independent of the process long-path policy. */
    wchar_t ext[32768];
    if ((usize)m + 4 >= ARRAY_COUNT(ext)) return NULL;
    ext[0] = L'\\';
    ext[1] = L'\\';
    ext[2] = L'?';
    ext[3] = L'\\';
    mem_copy(ext + 4, full, (usize)m * sizeof(wchar_t));
    ext[(usize)m + 4] = L'\0';

    /* LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR keeps the plugin's own dependencies
       resolvable while refusing the current directory. */
    HMODULE mod = LoadLibraryExW(ext, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                                  LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (mod == NULL) return NULL;

    Module* out = (Module*)HeapAlloc(GetProcessHeap(), 0, sizeof *out);
    if (out == NULL) {
        FreeLibrary(mod);
        return NULL;
    }
    out->handle = mod;
    return out;
}

void* platform_dll_symbol(Module* m, const char* name) {
    if (m == NULL || name == NULL) return NULL;
    return (void*)GetProcAddress(m->handle, name);
}

void platform_dll_unload(Module* m) {
    if (m == NULL) return;
    FreeLibrary(m->handle);
    HeapFree(GetProcessHeap(), 0, m);
}
