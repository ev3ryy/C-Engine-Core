#include <windows.h>

#include "base/assert.h"
#include "base/compiler.h"
#include "platform/platform.h"

/* Threads. The ThreadCtx travels explicitly to the start function; TLS only
   bridges external threads that call engine entry points without a context
   argument, which is the one use CLAUDE.md section 5 allows in platform/. */

struct Thread {
    HANDLE handle;
    ThreadFn fn;
    void* arg;
    ThreadCtx* ctx;
};

static __declspec(thread) ThreadCtx* t_thread_ctx;

static DWORD WINAPI win32_thread_start(LPVOID param);

ThreadCtx* platform_thread_ctx(void) { return t_thread_ctx; }

void platform_thread_ctx_set(ThreadCtx* ctx) { t_thread_ctx = ctx; }

u32 platform_thread_id(void) { return (u32)GetCurrentThreadId(); }

Thread* platform_thread_create(ThreadFn fn, void* arg, const char* name, ThreadCtx* ctx) {
    ASSERT(fn != NULL);
    Thread* t = (Thread*)HeapAlloc(GetProcessHeap(), 0, sizeof *t);
    if (t == NULL) return NULL;
    t->fn = fn;
    t->arg = arg;
    t->ctx = ctx;
    t->handle = CreateThread(NULL, 0, win32_thread_start, t, CREATE_SUSPENDED, NULL);
    if (t->handle == NULL) {
        HeapFree(GetProcessHeap(), 0, t);
        return NULL;
    }
    if (name != NULL && name[0] != '\0') {
        /* UTF-8 to UTF-16 at the platform boundary only (CLAUDE.md section 5).
           The name is display-only, so failure to set it is not an error. */
        wchar_t w[64];
        const int n = MultiByteToWideChar(CP_UTF8, 0, name, -1, w, (int)ARRAY_COUNT(w));
        if (n > 0) SetThreadDescription(t->handle, w);
    }
    if (ResumeThread(t->handle) == (DWORD)-1) {
        CloseHandle(t->handle);
        HeapFree(GetProcessHeap(), 0, t);
        return NULL;
    }
    return t;
}

static DWORD WINAPI win32_thread_start(LPVOID param) {
    Thread* t = (Thread*)param;
    t_thread_ctx = t->ctx;
    t->fn(t->arg);
    t_thread_ctx = NULL;
    return 0;
}

void platform_thread_join(Thread* t) {
    if (t == NULL) return;
    WaitForSingleObject(t->handle, INFINITE);
    CloseHandle(t->handle);
    HeapFree(GetProcessHeap(), 0, t);
}
