#ifndef PLATFORM_PLATFORM_H
#define PLATFORM_PLATFORM_H

#include "base/allocator.h"
#include "base/types.h"
#include "platform/thread.h"

/* The only platform header the rest of the engine includes. The backends (platform/win32, platform/linux_headless) have no headers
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
/* Byte copy without an intermediate allocation: the hot-reload path copies a
   DLL under a unique name on every reload, and a read/write pair would
   need the caller to know the exact allocation size to free it. */
b32 platform_fs_copy(Str src, Str dst);
/* False when the path is missing or still mapped; the reload path treats a
   failed delete as a leftover file, not a failed reload. */
b32 platform_fs_delete(Str path);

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

/* ---- window ----

   The process main thread owns the window and runs the pump; the engine loop
   runs on its own thread. A Win32 modal loop during a
   drag or resize blocks the pump thread, so it must never be the thread that
   simulates. Everything that touches the window is done on the pump thread;
   other threads ask through the reverse command channel below, which never
   blocks. The Linux headless backend has no window: every call there fails
   cleanly, and the input ring still works (it is portable). */

typedef struct WindowDesc {
    Str title;        /* UTF-8, copied; at most 128 bytes */
    u32 width;        /* client area, in pixels */
    u32 height;
} WindowDesc;

/* Process main thread only; false when a window is already open or the OS
   refuses. Registers Raw Input (keyboard and mouse, RIDEV_INPUTSINK). */
b32   platform_window_create(const WindowDesc* d);
/* Process main thread, after the pump returned. Safe to call with no window. */
void  platform_window_destroy(void);
void* platform_window_native(void); /* HWND; opaque to the core */

/* Pumps messages until the window closes; false on quit. The per-iteration
   form exists for tests and for a host that wants to run the pump itself;
   wait_ms caps one blocking wait (0 is a poll). */
b32  platform_window_pump(void);
b32  platform_window_pump_once(u32 wait_ms); /* false once the window is gone */
b32  platform_window_request_quit(void);     /* any thread; posts WM_CLOSE */

/* Reverse command channel: any thread, never blocks, false when the command
   ring is full or the window is gone. The pump applies the command on its next
   iteration, so the effect is asynchronous. */
b32   platform_window_set_title(Str utf8);
b32   platform_window_set_cursor(b32 visible, b32 locked);
b32   platform_window_set_fullscreen(b32 on);

/* Read back the live window state (pump thread; tests call it between pump
   iterations). get_title returns the UTF-8 byte count, or 0 when it does not
   fit in cap. */
usize platform_window_get_title(char* buf, usize cap);
b32   platform_window_is_fullscreen(void);
void  platform_window_client_size(u32* w, u32* h);

/* ---- input ----

   One single-producer, single-consumer ring connects the pump thread (raw
   input and XInput) to the engine thread's input phase. The producer is the
   thread that created the window; the consumer is the engine thread. A full
   ring refuses the event and counts it instead of blocking the pump.

   Key codes follow the classic keyCode values Win32 VK already uses: letters
   and digits are ASCII, and the PLAT_KEY_* constants below cover the rest.
   Mouse buttons and wheels use the PLAT_MOUSE_* / PLAT_WHEEL_* codes; gamepad
   buttons use the PLAT_PAD_* masks, axes PLAT_PAD_AXIS_*. */

typedef enum InputKind {
    INPUT_KEY_DOWN = 1,
    INPUT_KEY_UP,
    INPUT_MOUSE_MOVE,   /* a = dx, b = dy (relative) */
    INPUT_MOUSE_BUTTON_DOWN,
    INPUT_MOUSE_BUTTON_UP,
    INPUT_MOUSE_WHEEL,  /* code = axis, a = signed delta */
    INPUT_GAMEPAD_BUTTON_DOWN,
    INPUT_GAMEPAD_BUTTON_UP,
    INPUT_GAMEPAD_AXIS, /* code = axis, a = raw value */
} InputKind;

#define PLAT_KEY_BACKSPACE 0x08
#define PLAT_KEY_TAB       0x09
#define PLAT_KEY_ENTER     0x0D
#define PLAT_KEY_ESCAPE    0x1B
#define PLAT_KEY_SPACE     0x20
#define PLAT_KEY_LEFT      0x25
#define PLAT_KEY_UP        0x26
#define PLAT_KEY_RIGHT     0x27
#define PLAT_KEY_DOWN      0x28
#define PLAT_KEY_SHIFT     0x10
#define PLAT_KEY_CONTROL   0x11
#define PLAT_KEY_ALT       0x12
#define PLAT_KEY_F1        0x70

#define PLAT_MOUSE_LEFT    0
#define PLAT_MOUSE_RIGHT   1
#define PLAT_MOUSE_MIDDLE  2
#define PLAT_MOUSE_X1      3
#define PLAT_MOUSE_X2      4

#define PLAT_WHEEL_VERTICAL   0
#define PLAT_WHEEL_HORIZONTAL 1

#define PLAT_PAD_DPAD_UP        0x0001
#define PLAT_PAD_DPAD_DOWN      0x0002
#define PLAT_PAD_DPAD_LEFT      0x0004
#define PLAT_PAD_DPAD_RIGHT     0x0008
#define PLAT_PAD_START          0x0010
#define PLAT_PAD_BACK           0x0020
#define PLAT_PAD_LEFT_THUMB     0x0040
#define PLAT_PAD_RIGHT_THUMB    0x0080
#define PLAT_PAD_LEFT_SHOULDER  0x0100
#define PLAT_PAD_RIGHT_SHOULDER 0x0200
#define PLAT_PAD_A              0x1000
#define PLAT_PAD_B              0x2000
#define PLAT_PAD_X              0x4000
#define PLAT_PAD_Y              0x8000

#define PLAT_PAD_AXIS_LX 0
#define PLAT_PAD_AXIS_LY 1
#define PLAT_PAD_AXIS_RX 2
#define PLAT_PAD_AXIS_RY 3
#define PLAT_PAD_AXIS_LT 4
#define PLAT_PAD_AXIS_RT 5

typedef struct InputEvent {
    u32 kind;   /* InputKind */
    u32 device; /* 0: keyboard/mouse, 1..4: gamepad index + 1 */
    u32 code;   /* key, button, wheel axis, gamepad mask or axis index */
    i32 a;      /* value: 1/0 for keys and buttons, delta or axis reading */
    i32 b;      /* dy for motion, extended-key flag (1 for right ctrl/alt) */
} InputEvent;

typedef struct InputStats {
    u64 pushed;  /* accepted events */
    u64 dropped; /* events a full ring refused */
    u64 queued;  /* events in the ring right now */
} InputStats;

/* Engine thread: false when the ring is empty. */
b32 platform_input_poll(InputEvent* out);
/* The producer side, for the pump thread and for a synthetic pump in tests:
   one thread may push. False when the ring is full. */
b32 platform_input_push(const InputEvent* e);
void platform_input_stats(InputStats* out);
/* Test hook: clears the ring and its counters. No producer or consumer may be
   running. */
void platform_input_reset_dbg(void);

/* ---- crash handler ----

   Installs the process unhandled-exception filter. On Windows it writes a
   minidump (dbghelp loaded dynamically, never linked) to dump_dir/crash.dmp
   and calls the optional dump hook with dump_dir/crash_prof.txt; the host uses
   that hook for the profiler flight recorder. Everything on the handler
   path is pre-allocated or stack-only, never a heap allocation or lock. The
   dump directory is created if missing. The Linux headless backend has no
   handler: the calls are inert stubs. */
#define PLATFORM_CRASH_DUMP_FILE "crash.dmp"
#define PLATFORM_CRASH_TEXT_FILE "crash_prof.txt"

typedef void (*PlatformCrashDumpFn)(Str text_path, void* user);

void platform_crash_install(Str dump_dir);
void platform_crash_uninstall(void);
/* Sets the auxiliary text dump hook (for example prof_crash_dump); NULL clears
   it. May be called before install. */
void platform_crash_set_dump_hook(PlatformCrashDumpFn fn, void* user);

#endif
