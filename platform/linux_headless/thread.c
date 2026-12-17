#define _GNU_SOURCE

#include <pthread.h>
#include <stdlib.h>

#include "base/assert.h"
#include "platform/platform.h"

/* pthreads wrapper mirroring win32/thread.c. The ThreadCtx travels through the
   trampoline argument; TLS only bridges external threads that call engine
   entry points without one (CLAUDE.md section 5). Deliberately minimal: this
   backend exists for TSan and CI, not as a second shipping platform. */

struct Thread {
    pthread_t handle;
    ThreadCtx* ctx;
    void* arg;
    ThreadFn fn;
};

static __thread ThreadCtx* t_ctx;

ThreadCtx* platform_thread_ctx(void) { return t_ctx; }

void platform_thread_ctx_set(ThreadCtx* ctx) { t_ctx = ctx; }

u32 platform_thread_id(void) { return (u32)(uintptr_t)pthread_self(); }

static void* trampoline(void* p) {
    Thread* t = (Thread*)p;
    t_ctx = t->ctx;
    t->fn(t->arg);
    return NULL;
}

Thread* platform_thread_create(ThreadFn fn, void* arg, const char* name, ThreadCtx* ctx) {
    ASSERT(fn != NULL);
    (void)name; /* thread names are a diagnostic nicety; no portable call here */

    Thread* t = (Thread*)calloc(1, sizeof *t);
    if (t == NULL) return NULL;
    t->fn = fn;
    t->arg = arg;
    t->ctx = ctx;

    if (pthread_create(&t->handle, NULL, trampoline, t) != 0) {
        free(t);
        return NULL;
    }
    return t;
}

void platform_thread_join(Thread* t) {
    if (t == NULL) return;
    pthread_join(t->handle, NULL);
    free(t);
}
