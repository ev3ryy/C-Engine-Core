#include "platform/platform.h"

#include <string.h>

#include "base/mem.h"
#include "host/config.h"
#include "host/loop.h"
#include "tests/test.h"

/* M7 test matrix (ROADMAP M7): input queue ordering and no loss with a
   synthetic pump, the command channel round-trip, a drag/resize not stalling
   the engine thread (the modal-loop reason for the design), and the headless
   tests staying unaffected by the window code.

   The window tests create a real (never shown) window on the test binary's
   main thread, which is exactly the ownership rule they check. They are gated
   to Win32; the Linux headless backend has no window by design and only the
   ring tests run there. */

static void push_key(u32 code, b32 down, i32 ext) {
    InputEvent e;
    e.kind = down ? INPUT_KEY_DOWN : INPUT_KEY_UP;
    e.device = 0;
    e.code = code;
    e.a = down ? 1 : 0;
    e.b = ext;
    TEST_ASSERT(platform_input_push(&e));
}

static void push_mouse_move(i32 dx, i32 dy) {
    InputEvent e;
    e.kind = INPUT_MOUSE_MOVE;
    e.device = 0;
    e.code = 0;
    e.a = dx;
    e.b = dy;
    TEST_ASSERT(platform_input_push(&e));
}

TEST(input_ring_preserves_order) {
    platform_input_reset_dbg();

    /* A plausible burst: press, move while held, release. */
    push_key('A', 1, 0);
    push_mouse_move(3, 4);
    push_mouse_move(5, 6);
    push_key('A', 0, 0);

    InputEvent e;
    TEST_ASSERT(platform_input_poll(&e));
    TEST_ASSERT_EQ(e.kind, INPUT_KEY_DOWN, "%llu");
    TEST_ASSERT_EQ(e.code, 'A', "%llu");

    TEST_ASSERT(platform_input_poll(&e));
    TEST_ASSERT_EQ(e.kind, INPUT_MOUSE_MOVE, "%llu");
    TEST_ASSERT_EQ(e.a, 3, "%lld");
    TEST_ASSERT_EQ(e.b, 4, "%lld");

    TEST_ASSERT(platform_input_poll(&e));
    TEST_ASSERT_EQ(e.kind, INPUT_MOUSE_MOVE, "%llu");
    TEST_ASSERT_EQ(e.a, 5, "%lld");
    TEST_ASSERT_EQ(e.b, 6, "%lld");

    TEST_ASSERT(platform_input_poll(&e));
    TEST_ASSERT_EQ(e.kind, INPUT_KEY_UP, "%llu");
    TEST_ASSERT_EQ(e.code, 'A', "%llu");

    TEST_ASSERT(!platform_input_poll(&e));

    InputStats st;
    platform_input_stats(&st);
    TEST_ASSERT_EQ(st.pushed, 4, "%llu");
    TEST_ASSERT_EQ(st.dropped, 0, "%llu");
    TEST_ASSERT_EQ(st.queued, 0, "%llu");
}

TEST(input_ring_refuses_when_full) {
    platform_input_reset_dbg();

    /* The ring holds 1024 events; one past that is refused and counted, never
       silently overwritten. */
    u32 accepted = 0;
    InputEvent e;
    e.kind = INPUT_KEY_DOWN;
    e.device = 0;
    e.code = 'K';
    e.a = 1;
    e.b = 0;
    for (u32 i = 0; i < 2000; ++i) {
        if (platform_input_push(&e)) ++accepted;
    }
    TEST_ASSERT_EQ(accepted, 1024, "%llu");

    InputStats st;
    platform_input_stats(&st);
    TEST_ASSERT_EQ(st.pushed, accepted, "%llu");
    TEST_ASSERT_EQ(st.dropped, 2000 - accepted, "%llu");
    TEST_ASSERT_EQ(st.queued, accepted, "%llu");

    /* Draining lets production resume: a lost sample was transient. */
    for (u32 i = 0; i < accepted; ++i) TEST_ASSERT(platform_input_poll(&e));
    TEST_ASSERT(platform_input_push(&e));
}

/* A producer thread pushes a known sequence while this thread drains; every
   event arrives, once, in order. A single producer means the assertion can be
   exact (the ring is SPSC by design). */
typedef struct Producer {
    volatile u32 done;
} Producer;

static void producer_fn(void* arg) {
    Producer* p = (Producer*)arg;
    for (u32 i = 0; i < 5000; ++i) {
        InputEvent e;
        e.kind = INPUT_KEY_DOWN;
        e.device = 0;
        e.code = i;
        e.a = 1;
        e.b = 0;
        /* A full ring refuses; the producer retries, which the real pump would
           too (it cannot block, but it can come back next iteration). */
        while (!platform_input_push(&e)) platform_yield();
    }
    __atomic_store_n(&p->done, 1, __ATOMIC_RELEASE);
}

TEST(input_ring_crosses_threads_in_order) {
    platform_input_reset_dbg();

    Producer p;
    p.done = 0;
    Thread* t = platform_thread_create(producer_fn, &p, "input-producer", NULL);
    TEST_ASSERT(t != NULL);

    u32 next = 0;
    while (!__atomic_load_n(&p.done, __ATOMIC_ACQUIRE) || next < 5000) {
        InputEvent e;
        if (!platform_input_poll(&e)) {
            platform_yield();
            continue;
        }
        TEST_ASSERT_EQ(e.code, next, "%llu");
        ++next;
    }
    platform_thread_join(t);
    TEST_ASSERT_EQ(next, 5000, "%llu");
}

#if defined(_WIN32)

/* ---- window creation, the modal-loop property, the command channel ---- */

static const WindowDesc k_test_desc = { STR_LIT("m7 test window"), 200, 120 };

/* The engine thread's stand-in for the host's windowed run: it ticks until the
   host tells it the window is gone, then reports that it finished. This is the
   host's `should_quit` contract in miniature. */
static volatile u32 t_closed;
static volatile u32 t_engine_finished;

static void quit_engine_fn(void* arg) {
    (void)arg;
    while (__atomic_load_n(&t_closed, __ATOMIC_ACQUIRE) == 0) platform_sleep_ns(50000);
    __atomic_store_n(&t_engine_finished, 1, __ATOMIC_RELEASE);
}

TEST(window_create_owns_the_main_thread) {
    TEST_ASSERT(platform_window_create(&k_test_desc));
    TEST_ASSERT(platform_window_native() != NULL);

    u32 w = 0;
    u32 h = 0;
    platform_window_client_size(&w, &h);
    /* The client area is exactly the requested size once the frame is added
       back at this monitor's DPI. */
    TEST_ASSERT_EQ(w, 200, "%llu");
    TEST_ASSERT_EQ(h, 120, "%llu");

    TEST_ASSERT(!platform_window_create(&k_test_desc)); /* one window only */

    platform_window_destroy();
    TEST_ASSERT(platform_window_native() == NULL);
}

TEST(window_command_channel_roundtrip) {
    TEST_ASSERT(platform_window_create(&k_test_desc));

    /* Each command is applied by the pump, so the effect is asynchronous: send,
       pump once, observe. */
    char title[64];
    TEST_ASSERT(platform_window_set_title((Str)STR_LIT("renamed")));
    TEST_ASSERT(platform_window_pump_once(0));
    TEST_ASSERT_EQ(platform_window_get_title(title, sizeof title), 7, "%llu");
    TEST_ASSERT_EQ(memcmp(title, "renamed", 7), 0, "%lld");

    TEST_ASSERT(platform_window_set_fullscreen(1));
    TEST_ASSERT(platform_window_pump_once(0));
    TEST_ASSERT(platform_window_is_fullscreen());
    TEST_ASSERT(platform_window_set_fullscreen(0));
    TEST_ASSERT(platform_window_pump_once(0));
    TEST_ASSERT(!platform_window_is_fullscreen());

    /* Commands keep their order: two titles, one pump applies both in order. */
    TEST_ASSERT(platform_window_set_title((Str)STR_LIT("first")));
    TEST_ASSERT(platform_window_set_title((Str)STR_LIT("second")));
    TEST_ASSERT(platform_window_pump_once(0));
    TEST_ASSERT_EQ(platform_window_get_title(title, sizeof title), 6, "%llu");
    TEST_ASSERT_EQ(memcmp(title, "second", 6), 0, "%lld");

    /* A long title is refused before it reaches the ring. */
    char big[300];
    mem_set(big, 'x', sizeof big);
    Str too_long;
    too_long.ptr = big;
    too_long.len = sizeof big;
    TEST_ASSERT(!platform_window_set_title(too_long));

    platform_window_destroy();
}

/* The reason the window lives off the engine thread: a modal loop (a drag or a
   resize) must not stop the engine from ticking. A synthetic stand-in for the
   modal loop is a loop that runs the pump and never returns on its own; the
   engine thread keeps producing while it spins. */
typedef struct EngineTick {
    volatile u32 ticks;
    volatile u32 stop;
} EngineTick;

static void engine_tick_fn(void* arg) {
    EngineTick* t = (EngineTick*)arg;
    while (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE) == 0) {
        __atomic_fetch_add(&t->ticks, 1, __ATOMIC_RELAXED);
        platform_sleep_ns(100000); /* 0.1 ms: the engine keeps simulating */
    }
}

TEST(window_modal_loop_does_not_stall_the_engine) {
    TEST_ASSERT(platform_window_create(&k_test_desc));

    EngineTick t;
    t.ticks = 0;
    t.stop = 0;
    Thread* engine = platform_thread_create(engine_tick_fn, &t, "engine-tick", NULL);
    TEST_ASSERT(engine != NULL);

    /* The "modal loop": pump repeatedly for ~20 ms without ever returning to
       the engine, the way a resize does inside DefWindowProc. */
    const u32 start = __atomic_load_n(&t.ticks, __ATOMIC_RELAXED);
    const u64 t0 = platform_time_ns();
    while (platform_time_ns() - t0 < 20000000ull) {
        TEST_ASSERT(platform_window_pump_once(0));
    }
    const u32 end = __atomic_load_n(&t.ticks, __ATOMIC_RELAXED);

    /* The engine ran on its own thread throughout: it made progress the pump
       thread did not gate. */
    TEST_ASSERT(end > start + 10);

    /* The pump thread could still send commands: the channel is not blocked by
       the engine either. */
    TEST_ASSERT(platform_window_set_title((Str)STR_LIT("busy")));

    __atomic_store_n(&t.stop, 1, __ATOMIC_RELEASE);
    platform_thread_join(engine);
    platform_window_destroy();
}

TEST(window_quit_closes_and_request_quit_is_async) {
    TEST_ASSERT(platform_window_create(&k_test_desc));
    /* request_quit only posts; the pump turns it into a close on its next
       iteration, so the engine learns through should_quit rather than a crash
       or a blocking wait. */
    TEST_ASSERT(platform_window_request_quit());
    TEST_ASSERT(!platform_window_pump_once(0));
    TEST_ASSERT(!platform_window_pump_once(0)); /* gone for good */

    /* Calls against a gone window fail cleanly. */
    TEST_ASSERT(!platform_window_set_title((Str)STR_LIT("too late")));
    TEST_ASSERT(platform_window_native() == NULL);

    /* The host's close path: the pump sees the close, sets its closed flag, and
       the engine thread — which polls it every frame — finishes; the window is
       then destroyed. This is the exact ordering host/main.c runs, exercised
       without a second process. */
    TEST_ASSERT(platform_window_create(&k_test_desc));
    __atomic_store_n(&t_closed, 0, __ATOMIC_RELEASE);
    Thread* engine = platform_thread_create(quit_engine_fn, NULL, "quit-engine", NULL);
    TEST_ASSERT(engine != NULL);
    TEST_ASSERT(platform_window_request_quit());
    /* Pump until the window is gone; a real host loops on pump_once(1) the same
       way, stopping on the false return. */
    while (platform_window_pump_once(0)) {
    }
    __atomic_store_n(&t_closed, 1, __ATOMIC_RELEASE);
    platform_thread_join(engine);
    TEST_ASSERT_EQ(__atomic_load_n(&t_engine_finished, __ATOMIC_ACQUIRE), 1, "%llu");
    platform_window_destroy(); /* idempotent after the close */
}

/* The handler the host would install: it sees the events in order through the
   loop's input phase, with no loss. */
typedef struct LoopInput {
    u32 count;
    u32 seen_keys[8];
    u32 nkeys;
} LoopInput;

static void loop_input_handler(Engine* e, const InputEvent* ev, void* user) {
    (void)e;
    LoopInput* li = (LoopInput*)user;
    if (ev->kind == INPUT_KEY_DOWN && li->nkeys < 8) {
        li->seen_keys[li->nkeys++] = ev->code;
    }
    ++li->count;
}

/* The input phase, as the loop runs it: drain the ring before the events
   flush, delivering to the callback in post order with no loss. */
TEST(loop_input_phase_drains_into_the_handler) {
    platform_input_reset_dbg();

    LoopInput li;
    mem_zero(&li, sizeof li);
    LoopCallbacks cb;
    cb.frame = NULL;
    cb.user = NULL;
    cb.events = NULL;
    cb.input = loop_input_handler;
    cb.should_quit = NULL;

    push_key(PLAT_KEY_LEFT, 1, 1);
    push_key(PLAT_KEY_RIGHT, 1, 1);
    push_mouse_move(1, -1);
    push_key('Z', 0, 0);

    InputEvent ev;
    while (platform_input_poll(&ev)) cb.input(NULL, &ev, &li);

    TEST_ASSERT_EQ(li.count, 4, "%llu");
    TEST_ASSERT_EQ(li.nkeys, 2, "%llu");
    TEST_ASSERT_EQ(li.seen_keys[0], PLAT_KEY_LEFT, "%llu");
    TEST_ASSERT_EQ(li.seen_keys[1], PLAT_KEY_RIGHT, "%llu");
}

#else /* !_WIN32: the headless backend has no window */

TEST(window_calls_fail_cleanly_headless) {
    TEST_ASSERT(!platform_window_create(NULL));
    TEST_ASSERT(platform_window_native() == NULL);
    TEST_ASSERT(!platform_window_pump_once(0));
    TEST_ASSERT(!platform_window_set_title((Str)STR_LIT("x")));
    platform_window_destroy();
}

#endif

void tests_register(TestList* l) {
    TEST_ADD(l, input_ring_preserves_order);
    TEST_ADD(l, input_ring_refuses_when_full);
    TEST_ADD(l, input_ring_crosses_threads_in_order);
#if defined(_WIN32)
    TEST_ADD(l, window_create_owns_the_main_thread);
    TEST_ADD(l, window_command_channel_roundtrip);
    TEST_ADD(l, window_modal_loop_does_not_stall_the_engine);
    TEST_ADD(l, window_quit_closes_and_request_quit_is_async);
    TEST_ADD(l, loop_input_phase_drains_into_the_handler);
#else
    TEST_ADD(l, window_calls_fail_cleanly_headless);
#endif
}
