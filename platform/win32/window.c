#include <windows.h>
#include <xinput.h>

#include "base/assert.h"
#include "base/compiler.h"
#include "base/mem.h"
#include "platform/platform.h"

/* Window, message pump, Raw Input and XInput.

   The process main thread owns the window and pumps it; the engine runs on its
   own thread. That split is the whole point: a Win32
   modal loop during a drag or a resize blocks whatever thread pumps, so the
   pump must never be the thread that simulates. The two talk one way through
   the input ring (platform/input.c, portable) and the other way through the
   reverse command channel below, which never blocks the pump.

   Window state lives in one static struct. the coding contract bans mutable
   globals in the *core*; the platform backends already hold process state
   (g_time, g_topo, g_platform_up), and there is exactly one window by design.

   DPI awareness is per-monitor v2 through the exe manifest (build.c embeds
   platform/win32/engine.manifest); WM_DPICHANGED resizes to the system's
   suggested rect. Fullscreen is borderless over the monitor, the transition
   that cannot fail or lose the window, and it is what the tests exercise;
   exclusive mode buys nothing without a renderer.

   Events are single-sourced: Raw Input is registered with RIDEV_NOLEGACY, so
   the pump sees no WM_KEYDOWN/WM_MOUSEMOVE at all and every key, button and
   motion sample arrives through WM_INPUT. One source means the ring order is
   the hardware order, with nothing to interleave. */

typedef enum WinCmdKind {
    WIN_CMD_NONE = 0,
    WIN_CMD_TITLE,
    WIN_CMD_CURSOR,
    WIN_CMD_FULLSCREEN,
} WinCmdKind;

#define WIN_CMD_CAP 16
#define WIN_TITLE_MAX 128 /* UTF-8 bytes; longer titles are refused */

typedef struct WinCmd {
    u32  kind; /* WinCmdKind */
    b32  a;    /* fullscreen on / cursor visible */
    b32  b;    /* cursor locked */
    u32  title_len;
    char title[WIN_TITLE_MAX];
    u32  ready; /* atomic: 0 while reserved, 1 when the producer is done */
} WinCmd;

typedef struct WinState {
    HWND hwnd;    /* atomic: published by create/destroy, read by any thread */
    HINSTANCE inst;
    u32  alive;   /* atomic: 1 between create and destroy */
    u32  owner_tid; /* the pump thread; every nested call asserts it */
    u32  client_w, client_h;
    RECT saved_rect;
    LONG saved_style;
    LONG saved_exstyle;
    char title[WIN_TITLE_MAX + 1]; /* UTF-8, NUL-terminated copy for get */
    u32  title_len;
    /* Bumped (release) after title/title_len change and (acquire) read before
       they do: the engine thread can read a command's effect, so the copy is
       published rather than left to the pump thread's stack. */
    u32  title_seq;
    b32  fullscreen; /* read back by the pump thread and by request paths */
    b32  cursor_visible;
    b32  cursor_locked;
} WinState;

/* Producer and consumer words of the command ring never share a line. */
static WinState g_win;
static _Alignas(CACHE_LINE) u32 g_cmd_reserve; /* atomic: any producer claims */
static _Alignas(CACHE_LINE) u32 g_cmd_read;    /* atomic: pump thread only */
static WinCmd g_cmds[WIN_CMD_CAP];
static u64 g_cmd_dropped; /* atomic */
static ATOM g_class_atom;

/* XInput is loaded on demand and never linked. xinput1_4.dll
   ships with Windows 8+; a missing DLL leaves gamepad input off, not the
   process dead. */
typedef DWORD(WINAPI* XiGetStateFn)(DWORD, XINPUT_STATE*);

typedef struct XiApi {
    XiGetStateFn get_state;
    b32          tried;
} XiApi;

typedef struct PadState {
    b32         connected;
    XINPUT_STATE prev;
} PadState;

static XiApi g_xi;
static PadState g_pads[XUSER_MAX_COUNT];

static LRESULT CALLBACK win_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

/* ---- reverse command channel ----
   MPSC: any thread reserves a slot with a CAS on g_cmd_reserve, fills it, then
   publishes it with a release store of `ready`; the pump thread consumes in
   reservation order. A producer that stalls between reserve and ready holds
   the pump at that slot for one iteration at most, and the next pump applies
   it — a command is late, never lost or reordered. Full is a refusal plus a
   counter: a blocking command would be the pump stall this design exists to
   avoid. */

/* Pump thread only, at create and destroy, with no producer live: both counters
   are rewound together, so the next window's first command sits at slot 0 of
   both sides. Zeroing only the reserve counter would leave a producer in a lap
   the pump's read counter never matches, wedging the ring until it wrapped. */
static void win_cmd_reset(void) {
    mem_zero(&g_cmd_reserve, sizeof g_cmd_reserve);
    mem_zero(&g_cmd_read, sizeof g_cmd_read);
    mem_zero(&g_cmd_dropped, sizeof g_cmd_dropped);
    mem_zero(g_cmds, sizeof g_cmds);
}

static b32 win_cmd_begin(u32 kind, WinCmd** out) {
    u32 pos = __atomic_load_n(&g_cmd_reserve, __ATOMIC_RELAXED);
    for (;;) {
        const u32 rd = __atomic_load_n(&g_cmd_read, __ATOMIC_ACQUIRE);
        if ((u32)(pos - rd) >= WIN_CMD_CAP) {
            __atomic_fetch_add(&g_cmd_dropped, 1, __ATOMIC_RELAXED);
            return 0;
        }
        u32 expect = pos;
        /* Relaxed: only the reservation counter is claimed here; the slot's
           contents are published later by the release store of `ready`. */
        if (__atomic_compare_exchange_n(&g_cmd_reserve, &expect, pos + 1, 0, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
            break;
        }
        pos = expect;
    }
    WinCmd* c = &g_cmds[pos % WIN_CMD_CAP];
    mem_zero(c, sizeof *c);
    c->kind = kind;
    *out = c;
    return 1;
}

static void win_cmd_publish(WinCmd* c) {
    /* Release: the slot writes above happen before the pump's acquire load of
       `ready` sees them. */
    __atomic_store_n(&c->ready, 1, __ATOMIC_RELEASE);
}

/* Pump thread only. Applies every command that is ready, in order; stops at
   the first slot a producer has not finished filling. */
static void win_cmd_apply(void);

/* ---- input translation ---- */

static void win_push(const InputEvent* e) { (void)platform_input_push(e); }

static void win_mouse(const RAWMOUSE* m) {
    if (m->usFlags & MOUSE_MOVE_ABSOLUTE) {
        /* Absolute device (a tablet): the engine's contract is relative
           motion, so an absolute sample has no sensible delta and is dropped
           rather than synthesized from the previous one. */
    } else if (m->lLastX != 0 || m->lLastY != 0) {
        InputEvent e;
        e.kind = INPUT_MOUSE_MOVE;
        e.device = 0;
        e.code = 0;
        e.a = m->lLastX;
        e.b = m->lLastY;
        win_push(&e);
    }

    static const struct {
        USHORT down;
        USHORT up;
        u32    code;
    } k_buttons[] = {
        { RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_LEFT_BUTTON_UP, PLAT_MOUSE_LEFT },
        { RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_UP, PLAT_MOUSE_RIGHT },
        { RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, PLAT_MOUSE_MIDDLE },
        { RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP, PLAT_MOUSE_X1 },
        { RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP, PLAT_MOUSE_X2 },
    };
    for (size_t i = 0; i < ARRAY_COUNT(k_buttons); ++i) {
        InputEvent e;
        e.device = 0;
        e.code = k_buttons[i].code;
        e.b = 0;
        if (m->usButtonFlags & k_buttons[i].down) {
            e.kind = INPUT_MOUSE_BUTTON_DOWN;
            e.a = 1;
            win_push(&e);
        }
        if (m->usButtonFlags & k_buttons[i].up) {
            e.kind = INPUT_MOUSE_BUTTON_UP;
            e.a = 0;
            win_push(&e);
        }
    }
    InputEvent e;
    e.device = 0;
    e.b = 0;
    if (m->usButtonFlags & RI_MOUSE_WHEEL) {
        e.kind = INPUT_MOUSE_WHEEL;
        e.code = PLAT_WHEEL_VERTICAL;
        e.a = (i32)(SHORT)m->usButtonData;
        win_push(&e);
    }
    if (m->usButtonFlags & RI_MOUSE_HWHEEL) {
        e.kind = INPUT_MOUSE_WHEEL;
        e.code = PLAT_WHEEL_HORIZONTAL;
        e.a = (i32)(SHORT)m->usButtonData;
        win_push(&e);
    }
}

static void win_keyboard(const RAWKEYBOARD* k) {
    /* 0xFF is VK__none_: a raw packet the OS uses to flag a device change, not
       a key. */
    if (k->VKey == 0xFF) return;
    InputEvent e;
    e.kind = (k->Flags & RI_KEY_BREAK) ? INPUT_KEY_UP : INPUT_KEY_DOWN;
    e.device = 0;
    e.code = k->VKey;
    e.a = e.kind == INPUT_KEY_DOWN ? 1 : 0;
    /* E0 marks the right-hand ctrl/alt and the nav keys the set has two of;
       keeping the bit lets the host tell left from right. */
    e.b = (k->Flags & RI_KEY_E0) ? 1 : 0;
    win_push(&e);
}

static void win_raw_input(HRAWINPUT raw_handle) {
    _Alignas(8) u8 buf[256];
    UINT size = sizeof buf;
    const UINT got = GetRawInputData(raw_handle, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER));
    if (got == (UINT)-1 || got > sizeof buf) return;
    const RAWINPUT* raw = (const RAWINPUT*)buf;
    if (raw->header.dwType == RIM_TYPEKEYBOARD) {
        win_keyboard(&raw->data.keyboard);
    } else if (raw->header.dwType == RIM_TYPEMOUSE) {
        win_mouse(&raw->data.mouse);
    }
}

/* ---- XInput ---- */

static u32 xinput_button_mask(WORD bits) {
    u32 mask = 0;
    if (bits & XINPUT_GAMEPAD_DPAD_UP) mask |= PLAT_PAD_DPAD_UP;
    if (bits & XINPUT_GAMEPAD_DPAD_DOWN) mask |= PLAT_PAD_DPAD_DOWN;
    if (bits & XINPUT_GAMEPAD_DPAD_LEFT) mask |= PLAT_PAD_DPAD_LEFT;
    if (bits & XINPUT_GAMEPAD_DPAD_RIGHT) mask |= PLAT_PAD_DPAD_RIGHT;
    if (bits & XINPUT_GAMEPAD_START) mask |= PLAT_PAD_START;
    if (bits & XINPUT_GAMEPAD_BACK) mask |= PLAT_PAD_BACK;
    if (bits & XINPUT_GAMEPAD_LEFT_THUMB) mask |= PLAT_PAD_LEFT_THUMB;
    if (bits & XINPUT_GAMEPAD_RIGHT_THUMB) mask |= PLAT_PAD_RIGHT_THUMB;
    if (bits & XINPUT_GAMEPAD_LEFT_SHOULDER) mask |= PLAT_PAD_LEFT_SHOULDER;
    if (bits & XINPUT_GAMEPAD_RIGHT_SHOULDER) mask |= PLAT_PAD_RIGHT_SHOULDER;
    if (bits & XINPUT_GAMEPAD_A) mask |= PLAT_PAD_A;
    if (bits & XINPUT_GAMEPAD_B) mask |= PLAT_PAD_B;
    if (bits & XINPUT_GAMEPAD_X) mask |= PLAT_PAD_X;
    if (bits & XINPUT_GAMEPAD_Y) mask |= PLAT_PAD_Y;
    return mask;
}

static void win_pad_axis(DWORD index, u32 axis, i32 value) {
    InputEvent e;
    e.kind = INPUT_GAMEPAD_AXIS;
    e.device = (u32)index + 1;
    e.code = axis;
    e.a = value;
    e.b = 0;
    win_push(&e);
}

static void win_pad_diff(DWORD index, const XINPUT_GAMEPAD* now, const XINPUT_GAMEPAD* was,
                         b32 fresh) {
    const u32 new_mask = xinput_button_mask(now->wButtons);
    const u32 old_mask = fresh ? 0 : xinput_button_mask(was->wButtons);
    static const u32 k_order[] = {
        PLAT_PAD_DPAD_UP,   PLAT_PAD_DPAD_DOWN,  PLAT_PAD_DPAD_LEFT,  PLAT_PAD_DPAD_RIGHT,
        PLAT_PAD_START,     PLAT_PAD_BACK,       PLAT_PAD_LEFT_THUMB, PLAT_PAD_RIGHT_THUMB,
        PLAT_PAD_LEFT_SHOULDER, PLAT_PAD_RIGHT_SHOULDER, PLAT_PAD_A, PLAT_PAD_B,
        PLAT_PAD_X,         PLAT_PAD_Y,
    };
    for (size_t i = 0; i < ARRAY_COUNT(k_order); ++i) {
        const u32 bit = k_order[i];
        if ((new_mask & bit) == (old_mask & bit)) continue;
        InputEvent e;
        e.kind = (new_mask & bit) ? INPUT_GAMEPAD_BUTTON_DOWN : INPUT_GAMEPAD_BUTTON_UP;
        e.device = (u32)index + 1;
        e.code = bit;
        e.a = (new_mask & bit) ? 1 : 0;
        e.b = 0;
        win_push(&e);
    }

    /* Axis changes are events too: a stick at rest sends nothing, which keeps a
       connected but idle pad from flooding the ring. */
    const i32 axes_now[6] = { now->sThumbLX, now->sThumbLY, now->sThumbRX,
                              now->sThumbRY, now->bLeftTrigger, now->bRightTrigger };
    const i32 axes_was[6] = { was->sThumbLX, was->sThumbLY, was->sThumbRX,
                              was->sThumbRY, was->bLeftTrigger, was->bRightTrigger };
    for (u32 a = 0; a < 6; ++a) {
        if (!fresh && axes_now[a] == axes_was[a]) continue;
        if (fresh && axes_now[a] == 0) continue;
        static const u32 k_axis_codes[6] = {
            PLAT_PAD_AXIS_LX, PLAT_PAD_AXIS_LY, PLAT_PAD_AXIS_RX,
            PLAT_PAD_AXIS_RY, PLAT_PAD_AXIS_LT, PLAT_PAD_AXIS_RT,
        };
        win_pad_axis(index, k_axis_codes[a], axes_now[a]);
    }
}

static void win_poll_xinput(void) {
    if (!g_xi.tried) {
        g_xi.tried = 1;
        HMODULE dll = LoadLibraryW(L"xinput1_4.dll");
        if (dll != NULL) {
            g_xi.get_state = (XiGetStateFn)(void*)GetProcAddress(dll, "XInputGetState");
        }
    }
    if (g_xi.get_state == NULL) return;

    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        XINPUT_STATE st;
        mem_zero(&st, sizeof st);
        if (g_xi.get_state(i, &st) != ERROR_SUCCESS) {
            if (g_pads[i].connected) {
                /* Release held buttons and zero the axes so a disconnect does
                   not leave stuck input in the consumer. */
                XINPUT_GAMEPAD zero;
                mem_zero(&zero, sizeof zero);
                win_pad_diff(i, &zero, &g_pads[i].prev.Gamepad, 0);
                g_pads[i].prev.Gamepad = zero;
            }
            g_pads[i].connected = 0;
            continue;
        }
        const b32 fresh = !g_pads[i].connected;
        win_pad_diff(i, &st.Gamepad, &g_pads[i].prev.Gamepad, fresh);
        g_pads[i].prev = st;
        g_pads[i].connected = 1;
    }
}

/* ---- window state changes (pump thread) ---- */

static void win_title_apply(const char* utf8, u32 len) {
    wchar_t w[WIN_TITLE_MAX + 1];
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, (int)len, w,
                                      (int)ARRAY_COUNT(w) - 1);
    if (n < 0) return;
    if (len > 0 && n == 0) return; /* invalid UTF-8: refuse the change */
    w[n] = L'\0';
    SetWindowTextW(g_win.hwnd, w);
    mem_copy(g_win.title, utf8, len);
    g_win.title[len] = '\0';
    __atomic_store_n(&g_win.title_len, len, __ATOMIC_RELAXED);
    /* Release: publishes the copy above to a reader that acquires title_seq. */
    __atomic_fetch_add(&g_win.title_seq, 1, __ATOMIC_RELEASE);
}

static void win_cursor_reclip(void) {
    if (!g_win.cursor_locked || g_win.hwnd == NULL) return;
    RECT r;
    if (!GetClientRect(g_win.hwnd, &r)) return;
    POINT tl = { r.left, r.top };
    POINT br = { r.right, r.bottom };
    ClientToScreen(g_win.hwnd, &tl);
    ClientToScreen(g_win.hwnd, &br);
    const RECT clip = { tl.x, tl.y, br.x, br.y };
    ClipCursor(&clip);
}

static void win_cursor_apply(b32 visible, b32 locked) {
    if (visible != g_win.cursor_visible) {
        if (visible) {
            while (ShowCursor(TRUE) < 0) {
            }
        } else {
            while (ShowCursor(FALSE) >= 0) {
            }
        }
        g_win.cursor_visible = visible;
    }
    if (locked != g_win.cursor_locked) {
        g_win.cursor_locked = locked;
        if (locked) win_cursor_reclip();
        else ClipCursor(NULL);
    }
}

static void win_fullscreen_apply(b32 on) {
    if (on == g_win.fullscreen) return;
    if (on) {
        GetWindowRect(g_win.hwnd, &g_win.saved_rect);
        g_win.saved_style = GetWindowLongW(g_win.hwnd, GWL_STYLE);
        g_win.saved_exstyle = GetWindowLongW(g_win.hwnd, GWL_EXSTYLE);

        MONITORINFO mi;
        mem_zero(&mi, sizeof mi);
        mi.cbSize = sizeof mi;
        const HMONITOR mon = MonitorFromWindow(g_win.hwnd, MONITOR_DEFAULTTONEAREST);
        if (!GetMonitorInfoW(mon, &mi)) return;
        SetWindowLongW(g_win.hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(g_win.hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        SetWindowLongW(g_win.hwnd, GWL_STYLE, g_win.saved_style);
        SetWindowLongW(g_win.hwnd, GWL_EXSTYLE, g_win.saved_exstyle);
        SetWindowPos(g_win.hwnd, NULL, g_win.saved_rect.left, g_win.saved_rect.top,
                     g_win.saved_rect.right - g_win.saved_rect.left,
                     g_win.saved_rect.bottom - g_win.saved_rect.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER);
    }
    g_win.fullscreen = on;
    /* Release/acquire pair with platform_window_is_fullscreen's load: the
       readback is the only window state a non-pump thread is offered. */
    __atomic_store_n(&g_win.fullscreen, on, __ATOMIC_RELEASE);
    win_cursor_reclip();
}

static void win_cmd_apply(void) {
    for (;;) {
        const u32 rd = __atomic_load_n(&g_cmd_read, __ATOMIC_RELAXED);
        const u32 rsv = __atomic_load_n(&g_cmd_reserve, __ATOMIC_ACQUIRE);
        if (rd == rsv) return;
        WinCmd* c = &g_cmds[rd % WIN_CMD_CAP];
        if (__atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) == 0) return; /* producer mid-fill */
        switch (c->kind) {
        case WIN_CMD_TITLE: win_title_apply(c->title, c->title_len); break;
        case WIN_CMD_CURSOR: win_cursor_apply(c->a, c->b); break;
        case WIN_CMD_FULLSCREEN: win_fullscreen_apply(c->a); break;
        default: break;
        }
        __atomic_store_n(&c->ready, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_cmd_read, rd + 1, __ATOMIC_RELEASE);
    }
}

/* ---- window procedure ---- */

static void win_refresh_client_size(void) {
    RECT r;
    if (GetClientRect(g_win.hwnd, &r)) {
        g_win.client_w = (u32)(r.right - r.left);
        g_win.client_h = (u32)(r.bottom - r.top);
        /* Release: a reader in platform_window_client_size pairs with this
           acquire load of the size pair. */
        __atomic_store_n(&g_win.client_h, g_win.client_h, __ATOMIC_RELEASE);
    }
}

static LRESULT CALLBACK win_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
    case WM_INPUT:
        win_raw_input((HRAWINPUT)lparam);
        return 0;
    case WM_SIZE:
        win_refresh_client_size();
        win_cursor_reclip();
        return 0;
    case WM_MOVE:
        win_cursor_reclip();
        return 0;
    case WM_DPICHANGED: {
        /* The system hands a suggested rect in physical pixels for the new DPI;
           taking it keeps the client area at the same size in logical units. */
        const RECT* suggested = (const RECT*)lparam;
        if (suggested != NULL) {
            SetWindowPos(hwnd, NULL, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    }
    case WM_CLOSE:
        win_fullscreen_apply(0);
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        /* The handle dies here, whether the close came through WM_CLOSE or a
           direct DestroyWindow; clearing it makes platform_window_native and
           request_quit see the window as gone. No PostQuitMessage: the quit
           flag it sets lingers in the thread queue past the next create and
           would be read as this window's death, and the pump already has
           `alive` to go by. */
        __atomic_store_n(&g_win.hwnd, NULL, __ATOMIC_RELEASE);
        __atomic_store_n(&g_win.alive, 0, __ATOMIC_RELEASE);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

/* ---- public API ---- */

static void win_register_class(HINSTANCE inst) {
    WNDCLASSEXW wc;
    mem_zero(&wc, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = win_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512)) /* IDC_ARROW */;
    wc.lpszClassName = L"CEngineWindow";
    g_class_atom = RegisterClassExW(&wc);
}

b32 platform_window_create(const WindowDesc* d) {
    ASSERT(d != NULL);
    if (__atomic_load_n(&g_win.alive, __ATOMIC_ACQUIRE)) return 0;
    if (d->title.len > WIN_TITLE_MAX || d->width == 0 || d->height == 0) return 0;

    const HINSTANCE inst = GetModuleHandleW(NULL);
    if (g_class_atom == 0) win_register_class(inst);
    if (g_class_atom == 0) return 0;

    wchar_t wtitle[WIN_TITLE_MAX + 1];
    const char* title = d->title.ptr != NULL ? d->title.ptr : "";
    const int tlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, title, (int)d->title.len,
                                         wtitle, (int)ARRAY_COUNT(wtitle) - 1);
    if (tlen <= 0 && d->title.len != 0) return 0;
    wtitle[tlen < 0 ? 0 : tlen] = L'\0';

    HWND hwnd = CreateWindowExW(0, L"CEngineWindow", wtitle, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                CW_USEDEFAULT, (int)d->width, (int)d->height, NULL, NULL, inst,
                                NULL);
    if (hwnd == NULL) return 0;

    /* The requested size is a client size; grow the window by its frame at the
       monitor's DPI so the canvas is exactly width x height. Done before the
       visible window publishes its title: WM_SETTEXT through a WM_SIZE handler
       would read stale state. */
    const UINT dpi = GetDpiForWindow(hwnd);
    RECT frame = { 0, 0, (LONG)d->width, (LONG)d->height };
    if (dpi != 0 && AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi)) {
        SetWindowPos(hwnd, NULL, 0, 0, frame.right - frame.left, frame.bottom - frame.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    /* Every field the struct carries is set before `alive` is published; the
       handle is written relaxed here and reached only through that release. */
    __atomic_store_n(&g_win.hwnd, hwnd, __ATOMIC_RELAXED);
    g_win.inst = inst;
    g_win.owner_tid = platform_thread_id();
    __atomic_store_n(&g_win.title_len, d->title.len, __ATOMIC_RELAXED);
    if (d->title.len > 0) mem_copy(g_win.title, d->title.ptr, d->title.len);
    g_win.title[d->title.len] = '\0';
    __atomic_store_n(&g_win.title_seq, 0, __ATOMIC_RELAXED);
    g_win.fullscreen = 0;
    g_win.cursor_visible = 1;
    g_win.cursor_locked = 0;
    win_refresh_client_size();

    /* NOLEGACY: every key and button comes through WM_INPUT only. INPUTSINK:
       input arrives even when the window is not the foreground window, which
       matches an engine that may be running unfocused. */
    RAWINPUTDEVICE rid[2];
    mem_zero(rid, sizeof rid);
    rid[0].usUsagePage = 0x01; /* generic desktop */
    rid[0].usUsage = 0x06;     /* keyboard */
    rid[0].dwFlags = RIDEV_INPUTSINK | RIDEV_NOLEGACY;
    rid[0].hwndTarget = hwnd;
    rid[1].usUsagePage = 0x01;
    rid[1].usUsage = 0x02; /* mouse */
    rid[1].dwFlags = RIDEV_INPUTSINK | RIDEV_NOLEGACY;
    rid[1].hwndTarget = hwnd;
    if (!RegisterRawInputDevices(rid, (UINT)ARRAY_COUNT(rid), sizeof rid[0])) {
        DestroyWindow(hwnd);
        __atomic_store_n(&g_win.hwnd, NULL, __ATOMIC_RELEASE);
        return 0;
    }

    /* Reset the command ring before publishing alive, so a producer that
       observes the new window cannot race the reset of the old ring. */
    win_cmd_reset();
    /* Published only after every step above succeeded and every field it
       describes is set, so the pump, the readbacks and the title copy see a
       fully written window. */
    __atomic_store_n(&g_win.alive, 1, __ATOMIC_RELEASE);

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    return 1;
}

void platform_window_destroy(void) {
    if (__atomic_load_n(&g_win.alive, __ATOMIC_ACQUIRE) == 0 && __atomic_load_n(&g_win.hwnd, __ATOMIC_ACQUIRE) == NULL) return;
    /* Release only the clip; restoring visibility restores the cursor count
       so the next window does not inherit a hidden cursor. */
    if (g_win.cursor_locked) win_cursor_apply(g_win.cursor_visible, 0);
    if (!g_win.cursor_visible) win_cursor_apply(1, 0);
    if (g_win.fullscreen) win_fullscreen_apply(0);
    if (IsWindow(g_win.hwnd)) DestroyWindow(g_win.hwnd);
    __atomic_store_n(&g_win.hwnd, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_win.alive, 0, __ATOMIC_RELEASE);
    win_cmd_reset(); /* the next create starts the ring empty on both sides */

    /* DestroyWindow posts WM_DESTROY (and nothing else) to this thread; draining
       leaves the queue clean for the next window. A foreign window's messages
       are not expected here: the process has exactly one. */
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
    }
}

void* platform_window_native(void) { return (void*)__atomic_load_n(&g_win.hwnd, __ATOMIC_ACQUIRE); }

b32 platform_window_pump_once(u32 wait_ms) {
    if (__atomic_load_n(&g_win.alive, __ATOMIC_ACQUIRE) == 0) return 0;
    ASSERT(platform_thread_id() == g_win.owner_tid); /* the pump has one thread */

    win_cmd_apply();

    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            __atomic_store_n(&g_win.alive, 0, __ATOMIC_RELEASE);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (__atomic_load_n(&g_win.alive, __ATOMIC_ACQUIRE) == 0) return 0;

    win_poll_xinput();
    /* Wait for input (or the timeout) without spinning. A zero timeout is a
       poll, which is what the tests want. */
    if (wait_ms != 0) {
        MsgWaitForMultipleObjectsEx(0, NULL, wait_ms, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    return __atomic_load_n(&g_win.alive, __ATOMIC_ACQUIRE);
}

b32 platform_window_pump(void) {
    while (platform_window_pump_once(1)) {
    }
    return 0;
}

b32 platform_window_request_quit(void) {
    HWND hwnd = __atomic_load_n(&g_win.hwnd, __ATOMIC_ACQUIRE);
    if (hwnd == NULL) return 0;
    if (!PostMessageW(hwnd, WM_CLOSE, 0, 0)) return 0;
    return 1;
}

b32 platform_window_set_title(Str utf8) {
    if (__atomic_load_n(&g_win.alive, __ATOMIC_ACQUIRE) == 0) return 0;
    if (utf8.len > WIN_TITLE_MAX) return 0;
    WinCmd* c = NULL;
    if (!win_cmd_begin(WIN_CMD_TITLE, &c)) return 0;
    c->title_len = (u32)utf8.len;
    if (utf8.len > 0) mem_copy(c->title, utf8.ptr, utf8.len);
    win_cmd_publish(c);
    return 1;
}

b32 platform_window_set_cursor(b32 visible, b32 locked) {
    if (__atomic_load_n(&g_win.alive, __ATOMIC_ACQUIRE) == 0) return 0;
    WinCmd* c = NULL;
    if (!win_cmd_begin(WIN_CMD_CURSOR, &c)) return 0;
    c->a = visible;
    c->b = locked;
    win_cmd_publish(c);
    return 1;
}

b32 platform_window_set_fullscreen(b32 on) {
    if (__atomic_load_n(&g_win.alive, __ATOMIC_ACQUIRE) == 0) return 0;
    WinCmd* c = NULL;
    if (!win_cmd_begin(WIN_CMD_FULLSCREEN, &c)) return 0;
    c->a = on;
    win_cmd_publish(c);
    return 1;
}

usize platform_window_get_title(char* buf, usize cap) {
    if (buf == NULL || cap == 0) return 0;
    /* Acquire: pairs with the release bump in win_title_apply, so the copy
       below sees a title that is fully written. */
    (void)__atomic_load_n(&g_win.title_seq, __ATOMIC_ACQUIRE);
    const u32 len = g_win.title_len;
    if ((usize)len + 1 > cap) return 0;
    mem_copy(buf, g_win.title, len);
    buf[len] = '\0';
    return len;
}

b32 platform_window_is_fullscreen(void) {
    return __atomic_load_n(&g_win.fullscreen, __ATOMIC_ACQUIRE);
}

void platform_window_client_size(u32* w, u32* h) {
    /* Acquire: pairs with the release store in win_refresh_client_size, so the
       pair is read as one published update. */
    (void)__atomic_load_n(&g_win.client_h, __ATOMIC_ACQUIRE);
    const u32 cw = g_win.client_w;
    const u32 ch = g_win.client_h;
    if (w != NULL) *w = cw;
    if (h != NULL) *h = ch;
}
