#define PLUGIN_BUILD 1

#include "plugin/plugin.h"

/* The demo plugin: a tiny counter that shows the whole
   contract in one file.

   - Its state lives in host memory (`DemoState`), never in a global.
   - It binds in `demo_bind`, called from both init and on_reload, so a reload
     re-creates its subscriptions instead of losing them.
   - It registers a service another plugin could consume, which is what the
     service tests and the reload path exercise.
   - v2 adds fields and migrates them from v1, which is what the reload tests
     drive.

   Built twice by build.c: as a DLL (plugins/demo.dll) and as a static desc
   linked into the exe (--plugins-static). The same source, the same desc. */

/* Built as v2 by default. build.c also builds a v1 variant from this same
   source (-DDEMO_VERSION=1) so the migration test can load a real older
   plugin and reload it into the newer one; v1's state is only `ticks`. */
#ifndef DEMO_VERSION
#define DEMO_VERSION 2
#endif

/* Test-only variant: on_reload binds then returns failure, and mutates the
   old_state it was given, so rollback tests cover the transactional path. */
#ifndef DEMO_RELOAD_FAIL
#define DEMO_RELOAD_FAIL 0
#endif

#define DEMO_SERVICE_NAME "demo.counter"
#define DEMO_SERVICE_VERSION 1u
#define DEMO_TICK_EVENT "demo.tick"

/* v1 had only `ticks` and allocated just that. v2 appends `reloads` and
   `migrated_from`; the layout change is exactly what migrate exists for, and
   the size difference is why a reload must allocate the NEW size. */
typedef struct DemoState {
    u64 ticks;
    u32 reloads;       /* v2 */
    u32 migrated_from; /* v2: the version this state was migrated from, 0 if none */
    u32 updates;
    u32 pad;
} DemoState;

/* The vtable this plugin publishes. A consumer sees this through a
   ServiceRef; a reload swaps the slot's contents, not the slot. */
typedef struct DemoCounterVt {
    u64 (*ticks)(void* state);
} DemoCounterVt;

static u64 demo_counter_ticks(void* state) {
    /* ticks is first in every version's state. */
    return state != NULL ? *(const u64*)state : 0;
}

static const DemoCounterVt g_demo_vt = { demo_counter_ticks };

typedef struct DemoEvent {
    u64 tick;
} DemoEvent;

static void demo_on_tick(ThreadCtx* ctx, const EventType* type, const void* payload, void* user);

/* The plugin's bindings, in one place so init and on_reload cannot drift. A
   host without an event bus (the benchmark binary) is not an error: the
   service still registers and the tick subscription is simply skipped. */
static b32 demo_bind(EngineAPI* api, void* state) {
    if (!api->service_register(api, DEMO_SERVICE_NAME, DEMO_SERVICE_VERSION, (void*)&g_demo_vt)) {
        api->log(api, PLUGIN_LOG_WARN, "demo", "could not register demo.counter");
    }
    EventType* tick = api->event_register(api, DEMO_TICK_EVENT, sizeof(DemoEvent));
    if (tick == NULL) return 1; /* no bus attached: nothing to subscribe to */
    return api->event_subscribe(api, tick, demo_on_tick, state);
}

static b32 demo_init(EngineAPI* api, void* state) {
#if DEMO_VERSION == 1
    /* v1's state is a bare u64 ticks; writing the v2 fields would overrun the
       buffer the host allocated for v1. */
    *(u64*)state = 0;
#else
    DemoState* s = (DemoState*)state;
    s->ticks = 0;
    s->reloads = 0;
    s->migrated_from = 0;
    s->updates = 0;
#endif
    api->log(api, PLUGIN_LOG_INFO, "demo", "init");
    return demo_bind(api, state);
}

static void demo_on_tick(ThreadCtx* ctx, const EventType* type, const void* payload, void* user) {
    (void)ctx;
    (void)type;
    /* ticks is the first field in every version, so the u64 view is safe for
       both: casting to DemoState in a v1 build would reach the v2 tail. */
    u64* ticks = (u64*)user;
    const DemoEvent* e = (const DemoEvent*)payload;
    if (ticks != NULL && e != NULL) *ticks += e->tick;
}

static b32 demo_update(ThreadCtx* ctx, void* state, f32 dt) {
    (void)ctx;
    (void)dt;
#if DEMO_VERSION == 1
    (void)state; /* v1 has no `updates` field */
#else
    DemoState* s = (DemoState*)state;
    ++s->updates;
#endif
    return 1;
}

static void demo_shutdown(void* state) {
    (void)state;
}

static b32 demo_on_reload(EngineAPI* api, void* old_state, void* new_state) {
#if DEMO_RELOAD_FAIL
    if (old_state != NULL) ((DemoState*)old_state)->ticks = 999999u;
    (void)demo_bind(api, new_state);
    api->log(api, PLUGIN_LOG_INFO, "demo", "reload failure requested");
    return 0;
#endif
#if DEMO_VERSION == 1
    /* v1's state is a bare u64; this build only runs as the OLD side of a
       migration, and the host guarantees new_state is this desc's size. */
    *(u64*)new_state = *(const u64*)old_state;
#else
    DemoState* ns = (DemoState*)new_state;
    /* The host allocates new_state at this desc's size and copies old_state
       into it only when the two sizes agree. A v1 -> v2 reload therefore
       arrives with a zeroed buffer that migrate filled; reading old_state's
       v2-only fields there would run past an 8-byte allocation. The version is
       not passed here, so the invariant is the size-safe one: on a same-size
       reload the host already copied everything, and on a size-changing one
       migrate did. Either way the counters are in new_state. */
    (void)old_state;
    ++ns->reloads;
#endif
    api->log(api, PLUGIN_LOG_INFO, "demo", "reloaded");
    return demo_bind(api, new_state);
}

static b32 demo_migrate(const void* old_state, u32 old_version, void* new_state) {
    DemoState* ns = (DemoState*)new_state;
    if (old_version == 1) {
        /* v1's DemoState was `{ u64 ticks; }`; everything else is new. */
        const u64* old_ticks = (const u64*)old_state;
        ns->ticks = *old_ticks;
        ns->migrated_from = 1;
        return 1;
    }
    return 0; /* no path from any other version */
}

/* The one export. */
PluginDesc* plugin_get_desc(void) {
    static PluginDesc desc;
    desc.api_version = PLUGIN_API_VERSION;
    desc.struct_size = sizeof(PluginDesc);
    desc.name = "demo";
    desc.version = DEMO_VERSION;
#if DEMO_VERSION == 1
    desc.state_size = sizeof(u64);
#else
    desc.state_size = sizeof(DemoState);
#endif
    desc.deps[0] = NULL;
    desc.init = demo_init;
    desc.update = demo_update;
    desc.shutdown = demo_shutdown;
    desc.on_reload = demo_on_reload;
    desc.migrate = demo_migrate;
    return &desc;
}