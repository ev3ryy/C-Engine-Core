#define _GNU_SOURCE

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

#include "base/assert.h"
#include "base/mem.h"
#include "platform/platform.h"

/* dlopen mirror of win32/dll.c. RTLD_NOW surfaces a missing symbol at load,
   so a plugin fails where it is loaded rather than mid-frame. */

struct Module {
    void* handle;
};

Module* platform_dll_load(Str path_utf8) {
    if (path_utf8.len == 0 || path_utf8.len >= 4094) return NULL;
    char path[4096];
    /* dlopen treats a name without a slash as a loader-search-path lookup;
       mirror the Win32 contract and open the file relative to the CWD. */
    if (memchr(path_utf8.ptr, '/', path_utf8.len) == NULL) {
        path[0] = '.';
        path[1] = '/';
        mem_copy(path + 2, path_utf8.ptr, path_utf8.len);
        path[path_utf8.len + 2] = '\0';
    } else {
        mem_copy(path, path_utf8.ptr, path_utf8.len);
        path[path_utf8.len] = '\0';
    }

    void* h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (h == NULL) return NULL;
    Module* m = (Module*)calloc(1, sizeof *m);
    if (m == NULL) {
        dlclose(h);
        return NULL;
    }
    m->handle = h;
    return m;
}

void* platform_dll_symbol(Module* m, const char* name) {
    if (m == NULL || name == NULL) return NULL;
    return dlsym(m->handle, name);
}

void platform_dll_unload(Module* m) {
    if (m == NULL) return;
    dlclose(m->handle);
    free(m);
}
