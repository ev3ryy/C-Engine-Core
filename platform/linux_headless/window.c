#include "base/assert.h"
#include "base/types.h"
#include "platform/platform.h"

/* The headless backend has no window (CLAUDE.md section 2: Linux is headless
   for TSan and CI only). Every window call fails cleanly; the input ring it
   would feed is portable (platform/input.c) and still works through
   platform_input_push, which is what the tests drive. */

b32 platform_window_create(const WindowDesc* d) {
    (void)d;
    return 0;
}

void platform_window_destroy(void) {}

void* platform_window_native(void) { return NULL; }

b32 platform_window_pump(void) { return 0; }

b32 platform_window_pump_once(u32 wait_ms) {
    (void)wait_ms;
    return 0; /* no window ever exists, so there is nothing to pump */
}

b32 platform_window_request_quit(void) { return 0; }

b32 platform_window_set_title(Str utf8) {
    (void)utf8;
    return 0;
}

b32 platform_window_set_cursor(b32 visible, b32 locked) {
    (void)visible;
    (void)locked;
    return 0;
}

b32 platform_window_set_fullscreen(b32 on) {
    (void)on;
    return 0;
}

usize platform_window_get_title(char* buf, usize cap) {
    (void)buf;
    (void)cap;
    return 0;
}

b32 platform_window_is_fullscreen(void) { return 0; }

void platform_window_client_size(u32* w, u32* h) {
    if (w != NULL) *w = 0;
    if (h != NULL) *h = 0;
}
