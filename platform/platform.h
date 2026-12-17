#ifndef PLATFORM_PLATFORM_H
#define PLATFORM_PLATFORM_H

#include "base/allocator.h"
#include "base/types.h"
#include "platform/thread.h"

/* The only platform header the rest of the engine includes (ROADMAP appendix
   A). The backends (platform/win32, platform/linux_headless) have no headers
   of their own: everything portable is declared here. */

/* Timeout value for platform_wait that never expires. Named rather than 0 so a
   zero timeout stays expressible (a poll). */
#define PLATFORM_WAIT_INFINITE 0xFFFFFFFFu

b32  platform_init(void);
void platform_shutdown(void);
void platform_sleep_ns(u64 ns);
void platform_yield(void);

u64  platform_time_ns(void);      /* monotonic, integer nanoseconds */
u64  platform_ticks(void);        /* TSC when invariant, else QPC/clock ticks */
void platform_time_calibrate(void);

typedef struct Thread Thread;
typedef void (*ThreadFn)(void* arg);

/* Runs fn(arg) on a new thread with ctx installed as its current context.
   NULL when the thread cannot be created. */
Thread*    platform_thread_create(ThreadFn fn, void* arg, const char* name, ThreadCtx* ctx);
void       platform_thread_join(Thread* t);
u32        platform_thread_id(void);
ThreadCtx* platform_thread_ctx(void);
void       platform_thread_ctx_set(ThreadCtx* ctx);

/* Wait until *addr changes away from expected, or the timeout expires; returns
   on either. Spurious wakeups are allowed, so callers re-check the value
   (the WaitOnAddress/futex contract). The address must stay valid throughout. */
void platform_wait(u32* addr, u32 expected, u32 timeout_ms);
void platform_wake(u32* addr);

b32 platform_fs_read_all(Str path, Allocator* a, Span* out);
b32 platform_fs_write_all(Str path, Span data);
b32 platform_fs_mkdir(Str path);
i64 platform_fs_mtime_ns(Str path); /* -1 when the path does not exist */

typedef struct Module Module;

Module* platform_dll_load(Str path_utf8); /* NULL on failure */
void*   platform_dll_symbol(Module* m, const char* name);
void    platform_dll_unload(Module* m);

typedef struct CpuInfo {
    u32 physical;
    u32 logical;
    u64 efficiency_mask; /* bit i: logical CPU i is an efficiency core */
} CpuInfo;

CpuInfo platform_cpu_info(void);

/* Win32/errno text into buf, NUL-terminated; returns the length written. */
usize platform_error_text(u32 code, char* buf, usize cap);
usize platform_error_last(char* buf, usize cap);

#endif
