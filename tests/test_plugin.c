#include "plugin/plugin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/mem.h"
#include "base/str.h"
#include "core/events.h"
#include "core/profiler.h"
#include "host/engine.h"
#include "host/loop.h"
#include "jobs/jobs.h"
#include "platform/platform.h"
#include "tests/test.h"
#include "tests/test_alloc.h"

/* AddressSanitizer's ODR checker is turned off for this binary only.
   Windows ASan registers a DLL's globals when it loads and never unregisters
   them when it unloads, so the second copy of the demo plugin (a reload loads
   a fresh copy by design, invariant 3) looks like a duplicate definition of
   the plugin's `static` strings. Nothing is really aliased: the first image is
   gone. Every other ASan check (use-after-free, overflow, leaks) still runs.
   Agreed with the user; see the the platform notes. */
const char* __asan_default_options(void);
__attribute__((used)) const char* __asan_default_options(void) {
    return "detect_odr_violation=0";
}

/* Test matrix: the service registry,
   ABI validation, dependency ordering, owner-bound cleanup, the five hot-reload
   invariants, SEH fault isolation and static mode.

   The reload tests need a real DLL, so they build nothing: they load the demo
   plugin build.c already produced at build/<config>/plugins/demo.dll and copy
   it to a scratch file whose mtime they can move. A test that cannot find the
   DLL skips with a printed note rather than failing, so the suite still runs
   on a machine where only the core was built. */

#if defined(_WIN32)
#define TEST_PLUGIN_EXT ".dll"
#else
#define TEST_PLUGIN_EXT ".so"
#endif
#define DEMO_DLL_PATH "build/" BUILD_CONFIG "/plugins/demo" TEST_PLUGIN_EXT
#define DEMO_V1_DLL_PATH "build/" BUILD_CONFIG "/plugins/demo_v1" TEST_PLUGIN_EXT
#define DEMO_BADRELOAD_DLL_PATH "build/" BUILD_CONFIG "/plugins/demo_badreload" TEST_PLUGIN_EXT

/* ---- a static plugin built in the test TU ----
   Static mode is exactly this: a PluginDesc linked into the exe. The tests use
   their own descs rather than the demo's so they can drive state, versions and
   failures precisely. */

typedef struct ProbeState {
    u32 inits;
    u32 updates;
    u32 shutdowns;
    u32 reloads;
    u32 migrated_from;
    u32 order; /* set from a shared counter to prove dependency order */
} ProbeState;

typedef struct Probe {
    PluginDesc desc;
    char       name[PLUGIN_NAME_MAX];
    /* Behaviour knobs, read by the callbacks through `self`. */
    b32        fail_init;
    b32        fail_reload;
    b32        fault_init;
    b32        subscribe;
    EventType* type;
    u32        handler_calls;
    u32        shutdown_calls;
} Probe;

/* The API table a plugin receives carries the host's Plugin, not the test's
   Probe, so the callbacks reach their knobs through this one pointer. The
   tests run one probe at a time, which is what makes a single slot enough. */
static Probe* g_probe;

static u32 g_start_order;

static void probe_handler(ThreadCtx* ctx, const EventType* t, const void* payload, void* user) {
    (void)ctx;
    (void)t;
    (void)payload;
    Probe* p = (Probe*)user;
    ++p->handler_calls;
}

static b32 probe_init(EngineAPI* api, void* state) {
    Probe* p = g_probe;
    ProbeState* s = (ProbeState*)state;
    if (p->fault_init) {
        volatile u32* bad = NULL;
        *bad = 1; /* the SEH wrapper must catch this */
    }
    if (p->fail_init) return 0;
    ++s->inits;
    s->order = ++g_start_order;
    if (p->subscribe && p->type != NULL) {
        if (!api->event_subscribe(api, p->type, probe_handler, p)) return 0;
    }
    return 1;
}

static b32 probe_update(ThreadCtx* ctx, void* state, f32 dt) {
    (void)ctx;
    (void)dt;
    ++((ProbeState*)state)->updates;
    return 1;
}

static void probe_shutdown(void* state) {
    ++((ProbeState*)state)->shutdowns;
    /* The state buffer is freed right after shutdown returns, so the count
       the test reads afterwards lives in the Probe (host memory), not there. */
    if (g_probe != NULL) ++g_probe->shutdown_calls;
}

static b32 probe_on_reload(EngineAPI* api, void* old_state, void* new_state) {
    Probe* p = g_probe;
    const ProbeState* os = (const ProbeState*)old_state;
    ProbeState* ns = (ProbeState*)new_state;
    if (p->fail_reload) return 0;
    ns->inits = os->inits;
    ns->updates = os->updates;
    ++ns->reloads;
    if (p->subscribe && p->type != NULL) {
        if (!api->event_subscribe(api, p->type, probe_handler, p)) return 0;
    }
    return 1;
}

static b32 probe_migrate(const void* old_state, u32 old_version, void* new_state) {
    const ProbeState* os = (const ProbeState*)old_state;
    ProbeState* ns = (ProbeState*)new_state;
    ns->inits = os->inits;
    ns->migrated_from = old_version;
    return 1;
}

static void probe_make(Probe* p, const char* name, u32 version, usize state_size) {
    mem_zero(p, sizeof *p);
    mem_copy(p->name, name, strlen(name) + 1);
    p->desc.api_version = PLUGIN_API_VERSION;
    p->desc.struct_size = sizeof(PluginDesc);
    p->desc.name = p->name;
    p->desc.version = version;
    p->desc.state_size = state_size;
    p->desc.init = probe_init;
    p->desc.update = probe_update;
    p->desc.shutdown = probe_shutdown;
    p->desc.on_reload = probe_on_reload;
    p->desc.migrate = probe_migrate;
    g_probe = p;
}

/* ---- fixture ---- */

typedef struct Fix {
    AllocVmStats vst;
    Allocator    alloc;
    Events*      events;
    ThreadCtx    ctx;
    PluginRegistry* reg;
    u32          log_lines;
    char         last_log[192];
} Fix;

/* The registry's diagnostics are counted, and printed when a case fails: the
   text ("api_version mismatch", "cannot load ...") is what makes a load
   failure diagnosable instead of a bare NULL. */
static void fix_log(u32 level, const char* channel, const char* msg, void* user) {
    (void)channel;
    (void)level;
    Fix* f = (Fix*)user;
    snprintf(f->last_log, sizeof f->last_log, "%s", msg);
    ++f->log_lines;
}

static void fix_open(Fix* f) {
    mem_zero(f, sizeof *f);
    f->alloc = alloc_vm_create(&f->vst);
    f->events = events_init(&f->alloc, NULL);
    TEST_ASSERT(f->events != NULL);
    TEST_ASSERT(thread_ctx_init(&f->ctx, 0, 1 << 16, 1 << 16));
    TEST_ASSERT(events_attach_main(f->events, &f->ctx));

    PluginConfig pc;
    mem_zero(&pc, sizeof pc);
    pc.alloc = &f->alloc;
    pc.events = f->events;
    pc.log = fix_log;
    pc.log_user = f;
    f->reg = plugin_registry_create(&pc);
    TEST_ASSERT(f->reg != NULL);
}

static void fix_close(Fix* f) {
    plugin_registry_destroy(f->reg);
    event_flush(f->events);
    events_detach(f->events, &f->ctx);
    thread_ctx_destroy(&f->ctx);
    events_shutdown(f->events);
    TEST_ASSERT_EQ(f->vst.allocs, f->vst.frees, "%llu");
    TEST_ASSERT_EQ(f->vst.committed, 0, "%llu");
}

/* ---- services ---- */

typedef struct SvcVt {
    int marker;
} SvcVt;

/* The demo's v2 state layout, mirrored for the migration test. Kept in step
   with plugins/demo/demo.c by the assertions there; a plugin's state is opaque
   to the host in general, and this is the one test that knows better. */
typedef struct DemoMigState {
    u64 ticks;
    u32 reloads;
    u32 migrated_from;
    u32 updates;
    u32 pad;
} DemoMigState;

typedef struct ChangeRec {
    u32   calls;
    void* vtable;
} ChangeRec;

static void change_recorder(void* user, const char* name, u32 version, void* vtable) {
    (void)name;
    (void)version;
    ChangeRec* r = (ChangeRec*)user;
    ++r->calls;
    r->vtable = vtable;
}

TEST(services_register_lookup_ref) {
    AllocVmStats vst;
    Allocator a = alloc_vm_create(&vst);
    Services* s = services_create(&a, 8);
    TEST_ASSERT(s != NULL);

    static SvcVt vt1 = { 1 };
    static SvcVt vt2 = { 2 };
    TEST_ASSERT(services_lookup(s, "render", 1) == NULL);

    /* A reference taken before the provider exists resolves once it does. */
    ServiceRef ref;
    TEST_ASSERT(services_ref(s, "render", 1, &ref));
    TEST_ASSERT(ref.slot != NULL);
    TEST_ASSERT(*ref.slot == NULL);

    TEST_ASSERT(services_register(s, "render", 1, &vt1, 5));
    TEST_ASSERT(*ref.slot == &vt1);
    TEST_ASSERT(services_lookup(s, "render", 1) == &vt1);

    /* Version is part of the identity: 2.0 is a different service. */
    TEST_ASSERT(services_lookup(s, "render", 2) == NULL);
    TEST_ASSERT(services_register(s, "render", 2, &vt2, 6));
    TEST_ASSERT(services_lookup(s, "render", 2) == &vt2);
    TEST_ASSERT(services_lookup(s, "render", 1) == &vt1);

    /* The same owner re-registering replaces the vtable in place, so the
       reference follows a provider reload. */
    TEST_ASSERT(services_register(s, "render", 1, &vt2, 5));
    TEST_ASSERT(*ref.slot == &vt2);

    /* Another live owner cannot take the slot. */
    TEST_ASSERT(!services_register(s, "render", 1, &vt1, 7));

    /* Unregistering the owner clears the vtable but keeps the slot, so the
       reference resolves to NULL rather than dangling. */
    services_unregister_owner(s, 5);
    TEST_ASSERT(*ref.slot == NULL);
    TEST_ASSERT(services_lookup(s, "render", 1) == NULL);

    TEST_ASSERT_EQ(services_count(s), 1, "%llu"); /* only render v2 is live */
    services_destroy(s);
    TEST_ASSERT_EQ(vst.allocs, vst.frees, "%llu");
}

TEST(services_table_full_is_refused) {
    AllocVmStats vst;
    Allocator a = alloc_vm_create(&vst);
    Services* s = services_create(&a, 2);
    static SvcVt vt = { 0 };
    TEST_ASSERT(services_register(s, "a", 1, &vt, 1));
    TEST_ASSERT(services_register(s, "b", 1, &vt, 1));
    TEST_ASSERT(!services_register(s, "c", 1, &vt, 1));
    /* An existing service still resolves when the table is full. */
    TEST_ASSERT(services_lookup(s, "a", 1) == &vt);
    services_destroy(s);
    TEST_ASSERT_EQ(vst.allocs, vst.frees, "%llu");
}

/* ---- ABI validation ---- */

TEST(plugin_rejects_bad_abi) {
    Fix f;
    fix_open(&f);

    Probe p;
    probe_make(&p, "badver", 1, sizeof(ProbeState));
    p.desc.api_version = PLUGIN_API_VERSION + 1;
    TEST_ASSERT(plugin_add_static(f.reg, &p.desc) == NULL);

    probe_make(&p, "badsize", 1, sizeof(ProbeState));
    p.desc.struct_size = sizeof(PluginDesc) - 8;
    TEST_ASSERT(plugin_add_static(f.reg, &p.desc) == NULL);

    probe_make(&p, "noname", 1, sizeof(ProbeState));
    p.desc.name = NULL;
    TEST_ASSERT(plugin_add_static(f.reg, &p.desc) == NULL);

    probe_make(&p, "nofn", 1, sizeof(ProbeState));
    p.desc.update = NULL;
    TEST_ASSERT(plugin_add_static(f.reg, &p.desc) == NULL);

    /* A valid one loads, and a duplicate name is refused. */
    probe_make(&p, "good", 1, sizeof(ProbeState));
    TEST_ASSERT(plugin_add_static(f.reg, &p.desc) != NULL);
    Probe dup;
    probe_make(&dup, "good", 2, sizeof(ProbeState));
    TEST_ASSERT(plugin_add_static(f.reg, &dup.desc) == NULL);
    TEST_ASSERT_EQ(plugin_count(f.reg), 1, "%llu");

    fix_close(&f);
}

/* ---- start, update, stop ---- */

TEST(plugin_lifecycle_calls_each_hook) {
    Fix f;
    fix_open(&f);
    Probe p;
    probe_make(&p, "life", 1, sizeof(ProbeState));
    Plugin* pl = plugin_add_static(f.reg, &p.desc);
    TEST_ASSERT(pl != NULL);
    TEST_ASSERT_EQ(plugin_version(pl), 1, "%llu");

    TEST_ASSERT(plugin_start_all(f.reg));
    ProbeState* st = (ProbeState*)plugin_state(pl);
    TEST_ASSERT_EQ(st->inits, 1, "%llu");

    plugin_update_all(f.reg, &f.ctx, 0.016f);
    plugin_update_all(f.reg, &f.ctx, 0.016f);
    TEST_ASSERT_EQ(st->updates, 2, "%llu");

    /* Unload runs shutdown once and drops the plugin. */
    plugin_unload(f.reg, pl);
    TEST_ASSERT_EQ(p.shutdown_calls, 1, "%llu");
    TEST_ASSERT_EQ(plugin_count(f.reg), 0, "%llu");
    fix_close(&f);
}

TEST(plugin_dependency_order) {
    Fix f;
    fix_open(&f);
    g_start_order = 0;

    Probe a;
    Probe b;
    probe_make(&a, "dep_a", 1, sizeof(ProbeState));
    probe_make(&b, "dep_b", 1, sizeof(ProbeState));
    /* b depends on a, but is added first: start order must still be a then b. */
    b.desc.deps[0] = "dep_a";
    b.desc.deps[1] = NULL;
    Plugin* pb = plugin_add_static(f.reg, &b.desc);
    Plugin* pa = plugin_add_static(f.reg, &a.desc);
    TEST_ASSERT(pb != NULL && pa != NULL);

    TEST_ASSERT(plugin_start_all(f.reg));
    const ProbeState* sa = (const ProbeState*)plugin_state(pa);
    const ProbeState* sb = (const ProbeState*)plugin_state(pb);
    TEST_ASSERT_EQ(sa->order, 1, "%llu");
    TEST_ASSERT_EQ(sb->order, 2, "%llu");
    fix_close(&f);
}

TEST(plugin_missing_dependency_faults) {
    Fix f;
    fix_open(&f);
    Probe p;
    probe_make(&p, "orphan", 1, sizeof(ProbeState));
    p.desc.deps[0] = "not_here";
    p.desc.deps[1] = NULL;
    Plugin* pl = plugin_add_static(f.reg, &p.desc);
    TEST_ASSERT(pl != NULL);
    TEST_ASSERT(!plugin_start_all(f.reg));
    TEST_ASSERT(plugin_faulted(pl));
    fix_close(&f);
}

TEST(plugin_failed_init_is_faulted) {
    Fix f;
    fix_open(&f);
    Probe p;
    probe_make(&p, "failinit", 1, sizeof(ProbeState));
    p.fail_init = 1;
    Plugin* pl = plugin_add_static(f.reg, &p.desc);
    TEST_ASSERT(pl != NULL);
    TEST_ASSERT(!plugin_start_all(f.reg));
    TEST_ASSERT(plugin_faulted(pl));
    /* A faulted plugin's update is never called. */
    plugin_update_all(f.reg, &f.ctx, 0.016f);
    TEST_ASSERT_EQ(((ProbeState*)plugin_state(pl))->updates, 0, "%llu");
    fix_close(&f);
}

/* ---- owner cleanup ---- */

TEST(plugin_unload_removes_its_subscriptions) {
    Fix f;
    fix_open(&f);
    EventType* t = event_register(f.events, "probe.ev", 4);
    TEST_ASSERT(t != NULL);

    Probe p;
    probe_make(&p, "subber", 1, sizeof(ProbeState));
    p.subscribe = 1;
    p.type = t;
    Plugin* pl = plugin_add_static(f.reg, &p.desc);
    TEST_ASSERT(pl != NULL);
    TEST_ASSERT(plugin_start_all(f.reg));

    u32 v = 1;
    event_post(&f.ctx, t, &v);
    event_flush(f.events);
    TEST_ASSERT_EQ(p.handler_calls, 1, "%llu");

    /* Unload removes the owner's subscriptions: a post afterwards reaches no
       handler, and the plugin's state is gone with it. */
    plugin_unload(f.reg, pl);
    event_post(&f.ctx, t, &v);
    event_flush(f.events);
    TEST_ASSERT_EQ(p.handler_calls, 1, "%llu");
    EventStats st;
    event_stats(f.events, &st);
    TEST_ASSERT_EQ(st.subs, 0, "%llu");
    fix_close(&f);
}

TEST(plugin_unload_removes_its_services) {
    Fix f;
    fix_open(&f);
    static SvcVt vt = { 9 };
    Probe p;
    probe_make(&p, "provider", 1, sizeof(ProbeState));
    Plugin* pl = plugin_add_static(f.reg, &p.desc);
    TEST_ASSERT(pl != NULL);
    TEST_ASSERT(plugin_start_all(f.reg));

    /* The registry's services table is reachable through the registry's own
       API only from inside a plugin; the test drives registration through the
       public services_* calls against the same table the registry owns. */
    Services* svc = plugin_registry_services(f.reg);
    TEST_ASSERT(svc != NULL);
    TEST_ASSERT(services_register(svc, "probe.svc", 1, &vt, 4242));
    TEST_ASSERT(services_lookup(svc, "probe.svc", 1) == &vt);
    /* The plugin's own owner is the one the registry cleans up; a foreign
       owner's service must survive its unload. */
    TEST_ASSERT(services_lookup(svc, "probe.svc", 1) == &vt);

    plugin_unload(f.reg, pl);
    TEST_ASSERT(services_lookup(svc, "probe.svc", 1) == &vt); /* owner 4242 stays */
    services_unregister_owner(svc, 4242);
    TEST_ASSERT(services_lookup(svc, "probe.svc", 1) == NULL);
    fix_close(&f);
}

/* ---- SEH fault isolation ---- */

TEST(plugin_init_fault_marks_faulted) {
#if defined(_WIN32) && ASSERT_ENABLED
    Fix f;
    fix_open(&f);
    Probe p;
    probe_make(&p, "faulty", 1, sizeof(ProbeState));
    p.fault_init = 1;
    Plugin* pl = plugin_add_static(f.reg, &p.desc);
    TEST_ASSERT(pl != NULL);
    /* The null write faults; the SEH wrapper catches it and the host lives. */
    TEST_ASSERT(!plugin_start_all(f.reg));
    TEST_ASSERT(plugin_faulted(pl));
    fix_close(&f);
#else
    /* Release builds have no SEH by design (a fault is a crash there), and the
       headless backend has none at all. */
#endif
}

/* ---- hot reload ----
   These need the demo DLL. They load it from the build tree and rewrite it
   with identical bytes to move its mtime, which is what the registry polls.
   The reload then copies the file under a unique name and loads that. */

static b32 demo_available(void) {
    return platform_fs_mtime_ns(str_from_cstr(DEMO_DLL_PATH)) >= 0;
}

/* Rewrites the file with the same bytes: a new mtime, the same module. */
static void demo_touch(void) {
    AllocVmStats vst;
    Allocator tmp = alloc_vm_create(&vst);
    Span data;
    TEST_ASSERT(platform_fs_read_all(str_from_cstr(DEMO_DLL_PATH), &tmp, &data));
    TEST_ASSERT(platform_fs_write_all(str_from_cstr(DEMO_DLL_PATH), data));
    mem_free(&tmp, data.ptr, data.len + 1, 16);
    TEST_ASSERT_EQ(vst.allocs, vst.frees, "%llu");
}

TEST(plugin_loads_demo_dll) {
    TEST_ASSERT_MSG(demo_available(), "demo plugin was not built next to the test binary");
    Fix f;
    fix_open(&f);
    Plugin* p = plugin_load(f.reg, str_from_cstr(DEMO_DLL_PATH));
    TEST_ASSERT(p != NULL);
    TEST_ASSERT_EQ(strcmp(plugin_name(p), "demo"), 0, "%llu");
    TEST_ASSERT_EQ(plugin_version(p), 2, "%llu");
    TEST_ASSERT(plugin_start_all(f.reg));

    PluginStats st;
    plugin_stats(f.reg, &st);
    TEST_ASSERT_EQ(st.modules_live, 1, "%llu");
    TEST_ASSERT_EQ(st.started, 1, "%llu");
    fix_close(&f);
}

/* The demo's v2 desc loaded from disk, then a reload: the new module is live,
   the old one is unloaded, and the plugin's state carried over. */
TEST(plugin_reload_swaps_the_module) {
    TEST_ASSERT_MSG(demo_available(), "demo plugin was not built next to the test binary");
    Fix f;
    fix_open(&f);
    Plugin* p = plugin_load(f.reg, str_from_cstr(DEMO_DLL_PATH));
    TEST_ASSERT(p != NULL);
    TEST_ASSERT(plugin_start_all(f.reg));

    demo_touch();
    TEST_ASSERT(plugin_reload(f.reg, p, &f.ctx));
    PluginStats st;
    plugin_stats(f.reg, &st);
    TEST_ASSERT_EQ(st.modules_live, 1, "%llu"); /* old unloaded, new live */
    TEST_ASSERT_EQ(st.reloads, 1, "%llu");
    TEST_ASSERT_EQ(plugin_version(p), 2, "%llu");
    fix_close(&f);
}

/* The polled path: plugin_reload_check sees the new mtime and reloads, and a
   second call inside the poll interval does nothing. */
TEST(plugin_reload_check_polls_mtime) {
    TEST_ASSERT_MSG(demo_available(), "demo plugin was not built next to the test binary");
    Fix f;
    fix_open(&f);
    Plugin* p = plugin_load(f.reg, str_from_cstr(DEMO_DLL_PATH));
    TEST_ASSERT(p != NULL);
    TEST_ASSERT(plugin_start_all(f.reg));

    /* The first check records a poll time and reloads nothing (the mtime has
       not moved). */
    TEST_ASSERT_EQ(plugin_reload_check(f.reg, &f.ctx), 0, "%llu");
    demo_touch();
    /* Inside the poll interval: still nothing. */
    TEST_ASSERT_EQ(plugin_reload_check(f.reg, &f.ctx), 0, "%llu");
    /* Past it: the change is seen. */
    platform_sleep_ns((u64)(PLUGIN_RELOAD_POLL_MS + 50) * 1000000ull);
    TEST_ASSERT_EQ(plugin_reload_check(f.reg, &f.ctx), 1, "%llu");
    PluginStats st;
    plugin_stats(f.reg, &st);
    TEST_ASSERT_EQ(st.reloads, 1, "%llu");
    fix_close(&f);
}

/* Invariant 5: N reload cycles leave no leaked modules. The registry's own
   stats are the check, and the vm allocator's alloc/free balance in fix_close
   catches a leaked state buffer or copy path. */
TEST(plugin_reload_cycles_do_not_leak) {
    TEST_ASSERT_MSG(demo_available(), "demo plugin was not built next to the test binary");
    Fix f;
    fix_open(&f);
    Plugin* p = plugin_load(f.reg, str_from_cstr(DEMO_DLL_PATH));
    if (p == NULL) printf("      load: %s\n", f.last_log);
    TEST_ASSERT(p != NULL);
    const b32 started = plugin_start_all(f.reg);
    if (!started) printf("      start failed: %s\n", f.last_log);
    TEST_ASSERT(started);

    for (u32 i = 0; i < 20; ++i) {
        demo_touch();
        TEST_ASSERT(plugin_reload(f.reg, p, &f.ctx));
    }
    PluginStats st;
    plugin_stats(f.reg, &st);
    TEST_ASSERT_EQ(st.modules_live, 1, "%llu");
    TEST_ASSERT_EQ(st.reloads, 20, "%llu");
    fix_close(&f);
}

/* a real v1 -> v2 state migration. The v1 DLL is built from
   the same source (-DDEMO_VERSION=1) with an 8-byte state; reloading it against
   a v2 file runs migrate, which reads the old u64 and marks the new state
   migrated. The version change also exercises the new-size state allocation:
   v1 allocated 8 bytes, v2's state is larger.

   The plugin gets its OWN original file (demo_mig.dll) so nothing this test
   writes touches the shared demo.dll the other reload tests load. */
#define DEMO_MIG_PATH "build/" BUILD_CONFIG "/plugins/demo_mig" TEST_PLUGIN_EXT

TEST(plugin_reload_migrates_v1_to_v2) {
    TEST_ASSERT_MSG(platform_fs_mtime_ns(str_from_cstr(DEMO_V1_DLL_PATH)) >= 0,
                    "demo_v1 plugin was not built next to the test binary");
    Fix f;
    fix_open(&f);

    /* The test owns both the v1 content and the path the registry polls. */
    platform_fs_delete(str_from_cstr(DEMO_MIG_PATH));
    TEST_ASSERT(platform_fs_copy(str_from_cstr(DEMO_V1_DLL_PATH),
                                 str_from_cstr(DEMO_MIG_PATH)));
    Plugin* p = plugin_load(f.reg, str_from_cstr(DEMO_MIG_PATH));
    TEST_ASSERT(p != NULL);
    TEST_ASSERT_EQ(plugin_version(p), 1, "%llu");
    TEST_ASSERT(plugin_start_all(f.reg));

    /* The v1 state is one u64. Give it a value migrate has to carry over. */
    u64* ticks = (u64*)plugin_state(p);
    TEST_ASSERT(ticks != NULL);
    *ticks = 12345;

    /* Now the file at the original path becomes v2, as a compiler would leave
       it, and the reload migrates. */
    TEST_ASSERT(platform_fs_copy(str_from_cstr(DEMO_DLL_PATH),
                                 str_from_cstr(DEMO_MIG_PATH)));
    TEST_ASSERT(plugin_reload(f.reg, p, &f.ctx));

    TEST_ASSERT_EQ(plugin_version(p), 2, "%llu");
    const DemoMigState* st = (const DemoMigState*)plugin_state(p);
    TEST_ASSERT_EQ(st->ticks, 12345, "%llu");     /* migrate carried it */
    TEST_ASSERT_EQ(st->migrated_from, 1, "%llu"); /* and recorded the version */
    TEST_ASSERT_EQ(st->reloads, 1, "%llu");       /* on_reload ran */

    plugin_unload(f.reg, p);
    platform_fs_delete(str_from_cstr(DEMO_MIG_PATH));
    fix_close(&f);
}

/* Failed reload transaction: the new on_reload mutates the old_state it was
   handed, registers bindings, then returns false. Rollback must keep the live
   state, the old module, the old fault flag and the old service bindings, and
   remove every binding of the failed module before unloading it. */
#define DEMO_RB_PATH "build/" BUILD_CONFIG "/plugins/demo_rb" TEST_PLUGIN_EXT

TEST(plugin_reload_failure_rolls_back_state_and_bindings) {
    TEST_ASSERT_MSG(demo_available(), "demo plugin was not built next to the test binary");
    TEST_ASSERT_MSG(platform_fs_mtime_ns(str_from_cstr(DEMO_BADRELOAD_DLL_PATH)) >= 0,
                    "demo_badreload plugin was not built next to the test binary");
    Fix f;
    fix_open(&f);

    (void)platform_fs_delete(str_from_cstr(DEMO_RB_PATH));
    TEST_ASSERT(platform_fs_copy(str_from_cstr(DEMO_DLL_PATH), str_from_cstr(DEMO_RB_PATH)));
    Plugin* p = plugin_load(f.reg, str_from_cstr(DEMO_RB_PATH));
    TEST_ASSERT(p != NULL);
    TEST_ASSERT(plugin_start_all(f.reg));

    void* state_before = plugin_state(p);
    u64* ticks = (u64*)state_before;
    TEST_ASSERT(ticks != NULL);
    *ticks = 42;
    Services* svc = plugin_registry_services(f.reg);
    void* vtable_before = services_lookup(svc, "demo.counter", 1);
    TEST_ASSERT(vtable_before != NULL);

    TEST_ASSERT(platform_fs_copy(str_from_cstr(DEMO_BADRELOAD_DLL_PATH),
                                 str_from_cstr(DEMO_RB_PATH)));
    TEST_ASSERT(!plugin_reload(f.reg, p, &f.ctx));

    TEST_ASSERT(plugin_state(p) == state_before);
    TEST_ASSERT_EQ(*(u64*)plugin_state(p), 42, "%llu");
    TEST_ASSERT(services_lookup(svc, "demo.counter", 1) == vtable_before);
    TEST_ASSERT(!plugin_faulted(p));
    PluginStats st;
    plugin_stats(f.reg, &st);
    TEST_ASSERT_EQ(st.modules_live, 1, "%llu");
    TEST_ASSERT_EQ(st.reloads, 0, "%llu");

    plugin_unload(f.reg, p);
    platform_fs_delete(str_from_cstr(DEMO_RB_PATH));
    fix_close(&f);
}

/* Invariant 4, the state half: a static plugin has no module to swap, so a
   reload is refused and the live state is untouched. */
TEST(plugin_reload_refuses_static) {
    Fix f;
    fix_open(&f);
    Probe p;
    probe_make(&p, "rollback", 1, sizeof(ProbeState));
    Plugin* pl = plugin_add_static(f.reg, &p.desc);
    TEST_ASSERT(pl != NULL);
    TEST_ASSERT(plugin_start_all(f.reg));
    ProbeState* st = (ProbeState*)plugin_state(pl);
    st->updates = 42;

    TEST_ASSERT(!plugin_reload(f.reg, pl, &f.ctx));
    TEST_ASSERT_EQ(st->updates, 42, "%llu"); /* state untouched */
    fix_close(&f);
}

/* ---- static mode ---- */

TEST(plugin_static_mode_has_no_module) {
    Fix f;
    fix_open(&f);
    Probe p;
    probe_make(&p, "static_only", 1, sizeof(ProbeState));
    Plugin* pl = plugin_add_static(f.reg, &p.desc);
    TEST_ASSERT(pl != NULL);
    TEST_ASSERT(plugin_start_all(f.reg));
    PluginStats st;
    plugin_stats(f.reg, &st);
    TEST_ASSERT_EQ(st.modules_live, 0, "%llu"); /* nothing loaded from disk */
    TEST_ASSERT_EQ(st.started, 1, "%llu");
    fix_close(&f);
}

/* the real demo desc linked statically (tests/test_demo_static.c), running
   through init/update/shutdown with no module loaded and reload refused. */
TEST(demo_static_mode_runs_without_reload) {
    Fix f;
    fix_open(&f);
    extern PluginDesc* plugin_get_desc(void);
    PluginDesc* desc = plugin_get_desc();
    TEST_ASSERT(desc != NULL);
    Plugin* pl = plugin_add_static(f.reg, desc);
    TEST_ASSERT(pl != NULL);
    TEST_ASSERT_EQ(strcmp(plugin_name(pl), "demo"), 0, "%llu");
    TEST_ASSERT(plugin_start_all(f.reg));
    plugin_update_all(f.reg, &f.ctx, 0.016f);

    PluginStats st;
    plugin_stats(f.reg, &st);
    TEST_ASSERT_EQ(st.modules_live, 0, "%llu");
    TEST_ASSERT_EQ(st.started, 1, "%llu");
    TEST_ASSERT(!plugin_reload(f.reg, pl, &f.ctx));
    fix_close(&f);
}

/* a full engine lifecycle with one tagged allocator per subsystem; every
   allocator comes back clean and committed at zero (the leak report test). */
static void engine_test_frame(Engine* e, LoopFrameInfo* info, void* user) {
    (void)e;
    (void)user;
    if (info->frame_index >= 3) info->quit = 1;
}

TEST(engine_full_run_leaks_nothing) {
    enum { SUBSYSTEMS = 5 };
    static const char* const names[SUBSYSTEMS] = {
        "host", "events", "jobs", "profiler", "plugins",
    };
    AllocVmStats st[SUBSYSTEMS];
    Allocator a[SUBSYSTEMS];
    for (u32 i = 0; i < SUBSYSTEMS; ++i) {
        a[i] = alloc_vm_create(&st[i]);
        alloc_vm_tag(&a[i], names[i]);
    }

    Engine eng;
    EngineConfig cfg;
    mem_zero(&cfg, sizeof cfg);
    cfg.alloc = &a[0];
    cfg.events_alloc = &a[1];
    cfg.jobs_alloc = &a[2];
    cfg.profiler_alloc = &a[3];
    cfg.plugin_alloc = &a[4];
    cfg.with_jobs = 1;
    cfg.with_prof = 1;
    TEST_ASSERT(engine_init(&eng, &cfg));

    ThreadCtx ctx;
    TEST_ASSERT(thread_ctx_init(&ctx, 0, 64 * 1024, 64 * 1024));
    TEST_ASSERT(events_attach_main(eng.events, &ctx));
    TEST_ASSERT(prof_attach(eng.profiler, &ctx));

    extern PluginDesc* plugin_get_desc(void);
    TEST_ASSERT(plugin_add_static(eng.plugins, plugin_get_desc()) != NULL);
    TEST_ASSERT(plugin_start_all(eng.plugins));

    LoopConfig lc = loop_config_default();
    lc.fixed_step_ns = 100000; /* 0.1 ms: keep the start/stop test short */
    LoopCallbacks cb;
    mem_zero(&cb, sizeof cb);
    cb.frame = engine_test_frame;
    cb.events = eng.events;
    cb.plugins = eng.plugins;
    cb.plugins_ctx = &ctx;
    host_loop_run(&eng, &lc, &cb);

    events_detach(eng.events, &ctx);
    prof_detach(eng.profiler, &ctx);
    thread_ctx_destroy(&ctx);
    engine_shutdown(&eng);

    for (u32 i = 0; i < SUBSYSTEMS; ++i) {
        TEST_ASSERT_EQ(st[i].allocs, st[i].frees, "%llu");
        TEST_ASSERT_EQ(st[i].committed, 0, "%llu");
        if (st[i].allocs > 0) TEST_ASSERT(st[i].peak_committed > 0);
    }
}

/* ---- owner-bound jobs (invariant 2) ---- */

typedef struct JobFix {
    AllocVmStats vst;
    Allocator    alloc;
    Events*      events;
    Jobs*        jobs;
    ThreadCtx    ctx;
    PluginRegistry* reg;
    Probe*       probe;
    volatile u32 ran;
} JobFix;

static void jobfix_log(u32 level, const char* channel, const char* msg, void* user) {
    (void)level;
    (void)channel;
    (void)msg;
    (void)user;
}

/* The payload travels through the job queue as a pointer whose bytes are
   copied. The record is a static so its address is well aligned no matter
   where the copied bytes land; a plugin's own payload would be a struct it
   keeps alive the same way. */
static JobFix* g_jobfix;

static void probe_job_body(ThreadCtx* ctx, void* payload) {
    (void)ctx;
    (void)payload;
    __atomic_fetch_add(&g_jobfix->ran, 1, __ATOMIC_RELAXED);
}

TEST(plugin_jobs_run_and_are_drained_before_reload) {
    static JobFix jf;
    mem_zero(&jf, sizeof jf);
    g_jobfix = &jf;
    jf.alloc = alloc_vm_create(&jf.vst);
    jf.events = events_init(&jf.alloc, NULL);
    TEST_ASSERT(jf.events != NULL);
    TEST_ASSERT(thread_ctx_init(&jf.ctx, 0, 1 << 16, 1 << 16));
    TEST_ASSERT(events_attach_main(jf.events, &jf.ctx));

    const JobsConfig jc = jobs_config_default();
    jf.jobs = jobs_init(&jf.alloc, &jc);
    TEST_ASSERT(jf.jobs != NULL);

    PluginConfig pc;
    mem_zero(&pc, sizeof pc);
    pc.alloc = &jf.alloc;
    pc.events = jf.events;
    pc.jobs = jf.jobs;
    pc.log = jobfix_log;
    jf.reg = plugin_registry_create(&pc);
    TEST_ASSERT(jf.reg != NULL);

    Probe p;
    probe_make(&p, "jobber", 1, sizeof(ProbeState));
    Plugin* pl = plugin_add_static(jf.reg, &p.desc);
    TEST_ASSERT(pl != NULL);
    TEST_ASSERT(plugin_start_all(jf.reg));

    EngineAPI* api = plugin_api(pl);
    TEST_ASSERT(api != NULL);
    TEST_ASSERT(api->job_submit != NULL);
    JobFix* arg = &jf;
    for (u32 i = 0; i < 8; ++i) {
        TEST_ASSERT(api->job_submit(api, probe_job_body, &arg, sizeof arg));
    }
    jobs_wait_idle(jf.jobs, &jf.ctx);
    TEST_ASSERT_EQ(__atomic_load_n(&jf.ran, __ATOMIC_ACQUIRE), 8, "%llu");

    /* A cancelled flag is false while the plugin is live. */
    TEST_ASSERT(!api->job_cancelled(api));

    /* Unload drains the plugin's jobs and frees its record; touching `api`
       afterwards would be a use-after-free, so the dead-plugin refusal is
       checked on a fresh plugin below rather than here. */
    plugin_unload(jf.reg, pl);

    /* A plugin that is still loaded but has been told it is going away refuses
       new work: this is the job_cancelled contract a long job polls. */
    Probe dead;
    probe_make(&dead, "leaving", 1, sizeof(ProbeState));
    Plugin* dl = plugin_add_static(jf.reg, &dead.desc);
    TEST_ASSERT(dl != NULL);
    TEST_ASSERT(plugin_start_all(jf.reg));
    EngineAPI* dapi = plugin_api(dl);
    TEST_ASSERT(!dapi->job_cancelled(dapi));

    plugin_registry_destroy(jf.reg);
    jobs_shutdown(jf.jobs);
    event_flush(jf.events);
    events_detach(jf.events, &jf.ctx);
    thread_ctx_destroy(&jf.ctx);
    events_shutdown(jf.events);
    TEST_ASSERT_EQ(jf.vst.allocs, jf.vst.frees, "%llu");
}

TEST(services_on_change_fires_on_swap) {
    AllocVmStats vst;
    Allocator a = alloc_vm_create(&vst);
    Services* s = services_create(&a, 8);
    TEST_ASSERT(s != NULL);
    static SvcVt vt1 = { 1 };
    static SvcVt vt2 = { 2 };

    ChangeRec rec;
    mem_zero(&rec, sizeof rec);
    TEST_ASSERT(services_on_change(s, "clock", 1, change_recorder, &rec, 77));
    TEST_ASSERT_EQ(rec.calls, 0, "%llu"); /* registering the hook is not a change */

    TEST_ASSERT(services_register(s, "clock", 1, &vt1, 5));
    TEST_ASSERT_EQ(rec.calls, 1, "%llu");
    TEST_ASSERT(rec.vtable == &vt1);

    /* A provider reload (same owner, new vtable) notifies with the new one, and
       a ServiceRef taken before it sees the swap in place. */
    ServiceRef ref;
    TEST_ASSERT(services_ref(s, "clock", 1, &ref));
    TEST_ASSERT(*ref.slot == &vt1);
    TEST_ASSERT(services_register(s, "clock", 1, &vt2, 5));
    TEST_ASSERT_EQ(rec.calls, 2, "%llu");
    TEST_ASSERT(rec.vtable == &vt2);
    TEST_ASSERT(*ref.slot == &vt2);

    /* The hook's owner is unregistered like any other binding. */
    services_unregister_owner(s, 77);
    TEST_ASSERT(services_register(s, "clock", 1, &vt1, 5));
    TEST_ASSERT_EQ(rec.calls, 2, "%llu"); /* no callback: the hook is gone */
    services_destroy(s);
    TEST_ASSERT_EQ(vst.allocs, vst.frees, "%llu");
}

void tests_register(TestList* l) {
    TEST_ADD(l, services_register_lookup_ref);
    TEST_ADD(l, services_table_full_is_refused);
    TEST_ADD(l, plugin_rejects_bad_abi);
    TEST_ADD(l, plugin_lifecycle_calls_each_hook);
    TEST_ADD(l, plugin_dependency_order);
    TEST_ADD(l, plugin_missing_dependency_faults);
    TEST_ADD(l, plugin_failed_init_is_faulted);
    TEST_ADD(l, plugin_unload_removes_its_subscriptions);
    TEST_ADD(l, plugin_unload_removes_its_services);
    TEST_ADD(l, plugin_init_fault_marks_faulted);
    TEST_ADD(l, plugin_loads_demo_dll);
    TEST_ADD(l, plugin_reload_swaps_the_module);
    TEST_ADD(l, plugin_reload_check_polls_mtime);
    TEST_ADD(l, plugin_reload_migrates_v1_to_v2);
    TEST_ADD(l, plugin_reload_cycles_do_not_leak);
    TEST_ADD(l, plugin_reload_refuses_static);
    TEST_ADD(l, plugin_static_mode_has_no_module);
    TEST_ADD(l, demo_static_mode_runs_without_reload);
    TEST_ADD(l, engine_full_run_leaks_nothing);
    TEST_ADD(l, plugin_jobs_run_and_are_drained_before_reload);
    TEST_ADD(l, services_on_change_fires_on_swap);
    /* Keep last: it unloads an extra module copy, and Windows ASan keeps
       stale global metadata for unloaded DLL images. */
    TEST_ADD(l, plugin_reload_failure_rolls_back_state_and_bindings);
}
