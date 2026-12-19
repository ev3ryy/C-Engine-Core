#include "plugin/plugin.h"

#include <stdio.h>
#include <string.h>

#include "base/assert.h"
#include "base/mem.h"
#include "core/events.h"
#include "core/profiler.h"
#include "jobs/jobs.h"
#include "platform/platform.h"
#include "plugin/seh.h"

/* The plugin registry.

   A Plugin is one loaded (or statically linked) module plus the host-owned
   state it runs against. The registry owns the desc pointer, the state buffer
   and the module handle; a plugin owns nothing the host can see, which is what
   makes unload safe.

   Hot reload:
     1. only from plugin_reload_check, which the host calls at the frame
        barrier;
     2. the plugin's owner jobs are cancelled and drained, and owner bindings
        (events, services, change hooks) are snapshotted and removed before the
        old code is touched, so no callback can land in a module about to go;
     3. the DLL is copied to a unique name and loaded from the copy, so the
        compiler can rewrite the original without locking it;
     4. any failure (copy, load, ABI check, migrate, on_reload) removes the
        new bindings and module, then restores the pre-reload state, fault
        flag, module and old binding snapshot;
     5. the old module is unloaded only after the new one is live, so N cycles
        leave no loaded instance behind.

   A reloaded plugin's new state starts as a byte copy of the old one and then
   runs migrate (when the version changed) and on_reload, which is where it
   re-creates its bindings. A plugin that binds in init and not in on_reload
   loses its subscriptions on the first reload; the demo plugin shows the
   pattern. */

#define PLUGIN_MAX_SUBS 8 /* event subscriptions one plugin may hold */
#define PLUGIN_MAX_SERVICE_BINDINGS 64 /* at least PLUGIN_MAX_SERVICES */

/* One subscription's host-side record. The bus hands this back as `user`, so
   the trampoline reaches the plugin and its handler without a lookup, and a
   plugin may subscribe to several types. type is the registry entry used to
   re-register on rollback. */
typedef struct PluginSub {
    Plugin*       p;
    EventType*    type;
    PluginEventFn fn;
    void*         user;
    b32           active;
} PluginSub;

/* The host's view of a plugin. `desc` points into the module (or at a static
   desc), so it is only read while `module` is loaded. */
struct Plugin {
    PluginRegistry* reg;
    PluginDesc*     desc;
    Module*         module;   /* NULL for a static plugin */
    Str             path;     /* the DLL the module was loaded from; host memory */
    Str             original; /* the file a reload copies from */
    char            name[PLUGIN_NAME_MAX];
    u32             version;
    usize           state_size;
    void*           state;    /* host-owned, state_size bytes */
    OwnerId         owner;
    u64             mtime_ns;
    u32             gen;      /* bumped per successful reload */
    char*           dep_names[PLUGIN_MAX_DEPS]; /* host copies, NULL-terminated */
    u32             dep_count;
    EngineAPI       api;
    PluginSub       subs[PLUGIN_MAX_SUBS];
    u32             sub_count;
    b32             started;
    b32             is_static;
    b32             path_is_copy; /* path is a unique copy to delete on unload */
    /* Atomic flags: queued jobs and worker-side faults read them from other
       threads. live is cleared once unload begins; cancelling is set before a
       drain so cooperative jobs see job_cancelled and leave; needs_cleanup
       asks the frame thread to unbind a faulted plugin. */
    b32             live;
    b32             faulted;
    b32             cancelling;
    b32             needs_cleanup;
};

struct PluginRegistry {
    PluginConfig cfg;
    Services*    services;
    Plugin*      plugins[PLUGIN_MAX_PLUGINS];
    u32          count;
    u32          next_owner;
    u64          last_poll_ns;
    u32          reloads;
    u32          copy_seq; /* unique-name counter for DLL copies */
};

/* ---- small helpers ---- */

static void reg_log(PluginRegistry* r, u32 level, const char* channel, const char* msg) {
    if (r->cfg.log != NULL) r->cfg.log(level, channel, msg, r->cfg.log_user);
}

/* Copies a Str into a host buffer of cap bytes, NUL-terminated; false when it
   does not fit. */
static b32 str_copy_buf(char* dst, usize cap, Str s) {
    if (s.len == 0 || s.len >= cap) return 0;
    mem_copy(dst, s.ptr, s.len);
    dst[s.len] = '\0';
    return 1;
}

#if PLUGIN_HOT_RELOAD
static Str str_dup(Allocator* a, Str s) {
    Str out;
    out.ptr = NULL;
    out.len = 0;
    if (s.len == 0) return out;
    char* p = (char*)mem_alloc(a, s.len + 1, 1);
    if (p == NULL) return out;
    mem_copy(p, s.ptr, s.len);
    p[s.len] = '\0';
    out.ptr = p;
    out.len = s.len;
    return out;
}
#endif

static void str_free(Allocator* a, Str s) {
    if (s.ptr != NULL) mem_free(a, (void*)s.ptr, s.len + 1, 1);
}

#if PLUGIN_HOT_RELOAD
/* "dir/name_N.dll": the unique copy a load or reload loads from (invariant 3).
   The original's extension is preserved so the loader treats it as a DLL.

   The tag is the clock plus a per-registry counter, so two registries in one
   process (the tests create one per case) never reuse a name. A reused name
   would map the same module image twice and ASan reports its globals as an ODR
   violation - a real signal about a real aliasing, not a false positive to
   silence. */
static Str make_copy_path(Allocator* a, Str original, u64 tag) {
    Str out;
    out.ptr = NULL;
    out.len = 0;
    /* Split at the last '.' so "plugins/demo.dll" -> "plugins/demo_7.dll". */
    usize dot = original.len;
    for (usize i = original.len; i > 0; --i) {
        if (original.ptr[i - 1] == '.') {
            dot = i - 1;
            break;
        }
    }
    char num[32];
    const int n = snprintf(num, sizeof num, "%llu", (unsigned long long)tag);
    if (n <= 0 || (usize)n >= sizeof num) return out;
    const usize total = dot + 1 + (usize)n + (original.len - dot);
    char* p = (char*)mem_alloc(a, total + 1, 1);
    if (p == NULL) return out;
    usize o = 0;
    mem_copy(p + o, original.ptr, dot);
    o += dot;
    p[o++] = '_';
    mem_copy(p + o, num, (usize)n);
    o += (usize)n;
    mem_copy(p + o, original.ptr + dot, original.len - dot);
    o += original.len - dot;
    p[o] = '\0';
    out.ptr = p;
    out.len = o;
    return out;
}

/* A name no other load in this process has used: the monotonic clock units
   are not a uniqueness guarantee, so a per-registry counter breaks any tie. */
static u64 copy_tag(PluginRegistry* r) {
    return platform_time_ns() * 1000ull + (u64)(++r->copy_seq % 1000u);
}
#endif /* PLUGIN_HOT_RELOAD */

/* ---- ABI validation ---- */

/* Reads only the two version fields first, so a desc from another ABI can be
   refused without touching a layout this host does not know. */
static const char* desc_validate(const PluginDesc* d) {
    if (d == NULL) return "plugin_get_desc returned NULL";
    if (d->api_version != PLUGIN_API_VERSION) return "api_version mismatch";
    if (d->struct_size != sizeof(PluginDesc)) return "struct_size mismatch";
    if (d->name == NULL || d->name[0] == '\0') return "plugin has no name";
    if (strlen(d->name) >= PLUGIN_NAME_MAX) return "plugin name too long";
    if (d->init == NULL || d->update == NULL || d->shutdown == NULL) {
        return "plugin is missing init, update or shutdown";
    }
    if (d->state_size > 64u * 1024u * 1024u) return "state_size is implausibly large";
    return NULL;
}

/* ---- registry lifetime ---- */

PluginRegistry* plugin_registry_create(const PluginConfig* cfg) {
    ASSERT(cfg != NULL && cfg->alloc != NULL);
    PluginRegistry* r = (PluginRegistry*)mem_alloc(cfg->alloc, sizeof *r, 16);
    if (r == NULL) return NULL;
    mem_zero(r, sizeof *r);
    r->cfg = *cfg;
    r->services = services_create(cfg->alloc, PLUGIN_MAX_SERVICES);
    if (r->services == NULL) {
        mem_free(cfg->alloc, r, sizeof *r, 16);
        return NULL;
    }
    r->next_owner = 1; /* zero is never an owner */
    return r;
}

void plugin_registry_destroy(PluginRegistry* r) {
    if (r == NULL) return;
    plugin_unload_all(r);
    Allocator* a = r->cfg.alloc;
    services_destroy(r->services);
    mem_free(a, r, sizeof *r, 16);
}

static Plugin* reg_new_plugin(PluginRegistry* r) {
    if (r->count >= PLUGIN_MAX_PLUGINS) return NULL;
    Plugin* p = (Plugin*)mem_alloc(r->cfg.alloc, sizeof *p, 16);
    if (p == NULL) return NULL;
    mem_zero(p, sizeof *p);
    p->reg = r;
    p->owner = r->next_owner++;
    p->live = 1;
    return p;
}

static void reg_free_plugin(PluginRegistry* r, Plugin* p) {
    Allocator* a = r->cfg.alloc;
    if (p->state != NULL) mem_free(a, p->state, p->state_size, 16);
    for (u32 i = 0; i < p->dep_count; ++i) {
        if (p->dep_names[i] != NULL) mem_free(a, p->dep_names[i], strlen(p->dep_names[i]) + 1, 1);
    }
    str_free(a, p->path);
    str_free(a, p->original);
    mem_free(a, p, sizeof *p, 16);
}

/* Copies the dependency names into host memory. Resolution to plugins happens
   at start, so load order does not matter. */
static b32 reg_copy_deps(PluginRegistry* r, Plugin* p) {
    p->dep_count = 0;
    for (u32 i = 0; i < PLUGIN_MAX_DEPS; ++i) {
        const char* dep = p->desc->deps[i];
        if (dep == NULL) break;
        const usize len = strlen(dep);
        if (len == 0 || len >= PLUGIN_NAME_MAX) return 0;
        char* copy = (char*)mem_alloc(r->cfg.alloc, len + 1, 1);
        if (copy == NULL) return 0;
        mem_copy(copy, dep, len + 1);
        p->dep_names[p->dep_count++] = copy;
    }
    return 1;
}

/* ---- load ---- */

#if PLUGIN_HOT_RELOAD
static Module* reg_load_copy(PluginRegistry* r, Str original, Str* copy_path,
                             PluginDesc** desc);
#endif

static Plugin* reg_finish_load(PluginRegistry* r, Plugin* p, const char* who) {
    const char* err = desc_validate(p->desc);
    if (err != NULL) {
        char msg[192];
        snprintf(msg, sizeof msg, "%s: %s", who, err);
        reg_log(r, PLUGIN_LOG_ERROR, "plugin", msg);
        return NULL;
    }
    if (plugin_find(r, p->desc->name) != NULL) {
        char msg[192];
        snprintf(msg, sizeof msg, "%s: a plugin named '%s' is already loaded", who,
                 p->desc->name);
        reg_log(r, PLUGIN_LOG_ERROR, "plugin", msg);
        return NULL;
    }
    if (!str_copy_buf(p->name, sizeof p->name, str_from_cstr(p->desc->name))) return NULL;
    p->version = p->desc->version;
    p->state_size = p->desc->state_size;
    /* A zero-size state is legal (a stateless plugin); mem_alloc(0) is not, so
       the buffers stay NULL and every accessor tolerates that. */
    if (p->state_size != 0) {
        p->state = mem_alloc(r->cfg.alloc, p->state_size, 16);
        if (p->state == NULL) return NULL;
        mem_zero(p->state, p->state_size);
    }
    if (!reg_copy_deps(r, p)) return NULL;
    r->plugins[r->count++] = p;
    return p;
}

#if PLUGIN_HOT_RELOAD
/* Resolves plugin_get_desc out of a module. A function pointer is not a data
   pointer in C; the platform hands back a void* and the conversion goes
   through memcpy so no cast between incompatible pointer types is written. */
typedef struct DescCall {
    Module*     m;
    PluginDesc* desc;
} DescCall;

static b32 desc_call_body(void* user) {
    DescCall* c = (DescCall*)user;
    void* sym = platform_dll_symbol(c->m, "plugin_get_desc");
    if (sym == NULL) return 0;
    PluginDesc* (*get_desc)(void) = NULL;
    mem_copy(&get_desc, &sym, sizeof get_desc);
    c->desc = get_desc();
    return c->desc != NULL;
}

static PluginDesc* module_desc(Module* m) {
    DescCall c;
    c.m = m;
    c.desc = NULL;
    /* The export itself is plugin code: run it under the same dev fault
       boundary as every other call into a module. */
    const b32 rc = seh_call(desc_call_body, &c);
    if (rc <= 0) return NULL;
    return c.desc;
}

Plugin* plugin_load(PluginRegistry* r, Str path) {
    ASSERT(r != NULL);
    char path_buf[1024];
    if (!str_copy_buf(path_buf, sizeof path_buf, path)) return NULL;

    /* The first load copies too: a mapped DLL cannot be overwritten on
       Windows, so loading the original would lock it against the rebuild that
       a hot-reload workflow exists for. The original stays the mtime source
       and the reload's copy source. Remember the mtime before the copy: if
       the writer replaces the file mid-copy, the next poll still reloads. */
    const i64 mtime_before = platform_fs_mtime_ns(path);
    Str copy_path;
    PluginDesc* desc = NULL;
    Module* m = reg_load_copy(r, path, &copy_path, &desc);
    if (m == NULL) {
        char msg[1100];
        snprintf(msg, sizeof msg, "cannot load '%s'", path_buf);
        reg_log(r, PLUGIN_LOG_ERROR, "plugin", msg);
        return NULL;
    }

    Plugin* p = reg_new_plugin(r);
    if (p == NULL) {
        platform_dll_unload(m);
        platform_fs_delete(copy_path);
        str_free(r->cfg.alloc, copy_path);
        return NULL;
    }
    p->module = m;
    p->desc = desc;
    p->path = copy_path;
    p->path_is_copy = 1;
    p->original = str_dup(r->cfg.alloc, path);
    if (p->original.ptr == NULL && path.len != 0) {
        platform_dll_unload(m);
        p->module = NULL;
        platform_fs_delete(p->path);
        reg_free_plugin(r, p);
        return NULL;
    }
    p->mtime_ns = mtime_before >= 0 ? (u64)mtime_before : 0;
    if (reg_finish_load(r, p, path_buf) == NULL) {
        platform_dll_unload(m);
        p->module = NULL;
        /* The copy is ours to remove; the original is not. */
        platform_fs_delete(p->path);
        reg_free_plugin(r, p);
        return NULL;
    }
    return p;
}
#endif /* PLUGIN_HOT_RELOAD */

Plugin* plugin_add_static(PluginRegistry* r, const PluginDesc* desc) {
    ASSERT(r != NULL && desc != NULL);
    Plugin* p = reg_new_plugin(r);
    if (p == NULL) return NULL;
    p->is_static = 1;
    p->desc = (PluginDesc*)desc;
    if (reg_finish_load(r, p, "static") == NULL) {
        reg_free_plugin(r, p);
        return NULL;
    }
    return p;
}

/* ---- EngineAPI: the calls a plugin may make ---- */

static Plugin* api_plugin(EngineAPI* api) {
    ASSERT(api != NULL && api->host != NULL);
    return (Plugin*)api->host;
}

static void api_log(EngineAPI* api, u32 level, const char* channel, const char* msg) {
    Plugin* p = api_plugin(api);
    reg_log(p->reg, level, channel != NULL ? channel : "plugin", msg != NULL ? msg : "");
}

static u16 api_prof_zone_id(EngineAPI* api, const char* name) {
    Plugin* p = api_plugin(api);
    if (p->reg->cfg.profiler == NULL || name == NULL) return PROF_ZONE_NONE;
    return prof_zone_id(p->reg->cfg.profiler, name);
}

static EventType* api_event_register(EngineAPI* api, const char* name, usize size) {
    Plugin* p = api_plugin(api);
    if (p->reg->cfg.events == NULL || name == NULL) return NULL;
    return event_register(p->reg->cfg.events, name, size);
}

/* The trampoline runs on the frame thread. A fault inside a handler marks the
   plugin faulted; the bus keeps the subscription until the owner is unbound,
   but a faulted plugin's handler is never called again. */
typedef struct SubCall {
    PluginSub*    sub;
    ThreadCtx*    ctx;
    const EventType* type;
    const void*   payload;
} SubCall;

static b32 sub_call_body(void* user) {
    SubCall* c = (SubCall*)user;
    c->sub->fn(c->ctx, c->type, c->payload, c->sub->user);
    return 1;
}

static void reg_mark_faulted(Plugin* p) {
    __atomic_store_n(&p->faulted, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&p->needs_cleanup, 1, __ATOMIC_RELEASE);
}

static void api_event_trampoline(ThreadCtx* ctx, const EventType* t, const void* payload,
                                 void* user) {
    PluginSub* sub = (PluginSub*)user;
    Plugin* p = sub->p;
    if (!sub->active || __atomic_load_n(&p->faulted, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&p->live, __ATOMIC_ACQUIRE) || p->desc == NULL) {
        return;
    }
    SubCall c;
    c.sub = sub;
    c.ctx = ctx;
    c.type = t;
    c.payload = payload;
    if (seh_call(sub_call_body, &c) < 0) {
        char msg[192];
        snprintf(msg, sizeof msg, "%s: event handler faulted", p->name);
        reg_log(p->reg, PLUGIN_LOG_ERROR, "plugin", msg);
        reg_mark_faulted(p);
    }
}

static b32 api_event_subscribe(EngineAPI* api, EventType* t, PluginEventFn fn, void* user) {
    Plugin* p = api_plugin(api);
    if (p->reg->cfg.events == NULL || t == NULL || fn == NULL) return 0;
    if (p->sub_count >= PLUGIN_MAX_SUBS) return 0;
    PluginSub* sub = &p->subs[p->sub_count];
    sub->p = p;
    sub->type = t;
    sub->fn = fn;
    sub->user = user;
    sub->active = 1;
    if (!event_subscribe(p->reg->cfg.events, t, api_event_trampoline, sub, p->owner)) {
        sub->active = 0;
        return 0;
    }
    ++p->sub_count;
    return 1;
}

static void api_event_post(EngineAPI* api, ThreadCtx* ctx, EventType* t, const void* payload) {
    (void)api;
    if (ctx == NULL || t == NULL) return;
    event_post(ctx, t, payload);
}

static b32 api_service_register(EngineAPI* api, const char* name, u32 version, void* vtable) {
    Plugin* p = api_plugin(api);
    return services_register(p->reg->services, name, version, vtable, p->owner);
}

static b32 api_service_ref(EngineAPI* api, const char* name, u32 version, ServiceRef* out) {
    Plugin* p = api_plugin(api);
    return services_ref(p->reg->services, name, version, out);
}

/* A plugin job travels through the queue as a host-owned record, never as the
   plugin's own function pointer: after an unload or reload that pointer is
   code in a module that is gone. The trampoline below is host code and checks
   the plugin is still live before calling anything in it. */
typedef struct PluginJob {
    Plugin* p;
    void (*fn)(ThreadCtx*, void*);
    u32     size;
    u8      data[JOBS_PAYLOAD_MAX];
} PluginJob;

typedef struct JobCall {
    void (*fn)(ThreadCtx*, void*);
    ThreadCtx* ctx;
    void*      data;
} JobCall;

static b32 job_call_body(void* user) {
    JobCall* c = (JobCall*)user;
    c->fn(c->ctx, c->data);
    return 1;
}

static void api_job_trampoline(ThreadCtx* ctx, void* payload) {
    /* The queue copies the payload, so this is a pointer-sized slice of the
       job's inline buffer, not the record itself. */
    PluginJob* j = NULL;
    mem_copy(&j, payload, sizeof j);
    if (j == NULL) return;
    Plugin* p = j->p;
    const b32 runnable = __atomic_load_n(&p->live, __ATOMIC_ACQUIRE) &&
                         !__atomic_load_n(&p->cancelling, __ATOMIC_ACQUIRE) &&
                         !__atomic_load_n(&p->faulted, __ATOMIC_ACQUIRE);
    if (runnable && j->fn != NULL) {
        JobCall c;
        c.fn = j->fn;
        c.ctx = ctx;
        c.data = j->size != 0 ? j->data : NULL;
        if (seh_call(job_call_body, &c) < 0) {
            char msg[192];
            snprintf(msg, sizeof msg, "%s: job faulted", p->name);
            reg_log(p->reg, PLUGIN_LOG_ERROR, "plugin", msg);
            reg_mark_faulted(p);
        }
    }
    mem_free(p->reg->cfg.alloc, j, sizeof *j, 16);
}

static b32 api_job_submit(EngineAPI* api, void (*fn)(ThreadCtx*, void*), const void* payload,
                          usize size) {
    Plugin* p = api_plugin(api);
    if (p->reg->cfg.jobs == NULL || fn == NULL || size > JOBS_PAYLOAD_MAX) return 0;
    if (!__atomic_load_n(&p->live, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&p->cancelling, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&p->faulted, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    PluginJob* j = (PluginJob*)mem_alloc(p->reg->cfg.alloc, sizeof *j, 16);
    if (j == NULL) return 0;
    j->p = p;
    j->fn = fn;
    j->size = (u32)size;
    if (size != 0) mem_copy(j->data, payload, size);
    /* The job payload is a pointer, not the record: the record is bigger than
       JOBS_PAYLOAD_MAX and must outlive the queue's copy. On a refused submit
       the record is freed here, and the plugin runs the work inline. */
    const void* arg = j;
    if (!job_submit(p->reg->cfg.jobs, api_job_trampoline, &arg, sizeof arg, JOB_PRIO_LOW)) {
        mem_free(p->reg->cfg.alloc, j, sizeof *j, 16);
        return 0;
    }
    return 1;
}

static b32 api_job_cancelled(EngineAPI* api) {
    Plugin* p = api_plugin(api);
    return !__atomic_load_n(&p->live, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&p->cancelling, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&p->faulted, __ATOMIC_ACQUIRE);
}

static void api_create(Plugin* p) {
    EngineAPI* api = &p->api;
    mem_zero(api, sizeof *api);
    api->api_version = PLUGIN_API_VERSION;
    api->struct_size = sizeof(EngineAPI);
    api->owner = p->owner;
    api->host = p;
    api->log = api_log;
    api->prof_zone_id = api_prof_zone_id;
    api->event_register = api_event_register;
    api->event_subscribe = api_event_subscribe;
    api->event_post = api_event_post;
    api->service_register = api_service_register;
    api->service_ref = api_service_ref;
    api->job_submit = api_job_submit;
    api->job_cancelled = api_job_cancelled;
}

/* ---- SEH-wrapped plugin calls ---- */

typedef struct CallInit {
    Plugin* p;
    void*   state;
    void*   old_state;
} CallInit;

static b32 call_init_body(void* user) {
    CallInit* c = (CallInit*)user;
    return c->p->desc->init(&c->p->api, c->state);
}

#if PLUGIN_HOT_RELOAD
static b32 call_on_reload_body(void* user) {
    CallInit* c = (CallInit*)user;
    return c->p->desc->on_reload(&c->p->api, c->old_state, c->state);
}

typedef struct CallMigrate {
    Plugin*     p;
    const void* old_state;
    u32         old_version;
    void*       new_state;
} CallMigrate;

static b32 call_migrate_body(void* user) {
    CallMigrate* c = (CallMigrate*)user;
    return c->p->desc->migrate(c->old_state, c->old_version, c->new_state);
}
#endif

typedef struct CallUpdate {
    Plugin*   p;
    ThreadCtx* ctx;
    f32       dt;
} CallUpdate;

static b32 call_update_body(void* user) {
    CallUpdate* c = (CallUpdate*)user;
    return c->p->desc->update(c->ctx, c->p->state, c->dt);
}

static b32 call_shutdown_body(void* user) {
    Plugin* p = (Plugin*)user;
    p->desc->shutdown(p->state);
    return 1;
}

/* A non-faulting failure (init or on_reload returned 0) is not the same as a
   crash: the plugin is skipped, but the host does not call it a faulted
   module. The distinction matters for reload, where a failed on_reload must
   leave the live plugin usable. */
static b32 reg_call_soft(Plugin* p, SehCallFn fn, void* user, const char* what) {
    const b32 rc = seh_call(fn, user);
    if (rc < 0) {
        char msg[192];
        snprintf(msg, sizeof msg, "%s: %s faulted", p->name, what);
        reg_log(p->reg, PLUGIN_LOG_ERROR, "plugin", msg);
        reg_mark_faulted(p);
        return 0;
    }
    if (rc == 0) {
        char msg[192];
        snprintf(msg, sizeof msg, "%s: %s returned failure", p->name, what);
        reg_log(p->reg, PLUGIN_LOG_WARN, "plugin", msg);
        return 0;
    }
    return 1;
}

/* ---- start / update / stop ---- */

static void reg_unbind(PluginRegistry* r, Plugin* p);

/* Index of a loaded plugin by name, or r->count when absent. */
static u32 reg_plugin_index(const PluginRegistry* r, const char* name) {
    for (u32 i = 0; i < r->count; ++i) {
        if (strcmp(r->plugins[i]->name, name) == 0) return i;
    }
    return r->count;
}

/* Dependency order without recursion: repeatedly place plugins whose known
   dependencies are placed. Missing dependencies impose no order constraint
   (start reports them); if a cycle stalls progress, the remaining plugins are
   appended in load order and start faults them because a dependency is not
   started. */
static u32 reg_order(PluginRegistry* r, Plugin** out) {
    b32 placed[PLUGIN_MAX_PLUGINS];
    mem_zero(placed, sizeof placed);
    u32 n = 0;
    while (n < r->count) {
        b32 progress = 0;
        for (u32 i = 0; i < r->count; ++i) {
            if (placed[i]) continue;
            Plugin* p = r->plugins[i];
            b32 deps_ok = 1;
            for (u32 d = 0; d < p->dep_count; ++d) {
                const u32 di = reg_plugin_index(r, p->dep_names[d]);
                if (di < r->count && !placed[di]) {
                    deps_ok = 0;
                    break;
                }
            }
            if (!deps_ok) continue;
            out[n++] = p;
            placed[i] = 1;
            progress = 1;
        }
        if (!progress) {
            for (u32 i = 0; i < r->count; ++i) {
                if (!placed[i]) {
                    out[n++] = r->plugins[i];
                    placed[i] = 1;
                }
            }
        }
    }
    return n;
}

static b32 reg_init_one(PluginRegistry* r, Plugin* p) {
    if (p->started) return 1;
    if (__atomic_load_n(&p->faulted, __ATOMIC_ACQUIRE)) return 0;
    api_create(p);
    if (p->state_size != 0) mem_zero(p->state, p->state_size);
    CallInit c;
    c.p = p;
    c.state = p->state;
    c.old_state = NULL;
    if (!reg_call_soft(p, call_init_body, &c, "init")) {
        /* init failing is a fault for this plugin: it is skipped from then on,
           and its half-created bindings are removed. */
        reg_unbind(r, p);
        __atomic_store_n(&p->faulted, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&p->needs_cleanup, 0, __ATOMIC_RELEASE);
        return 0;
    }
    p->started = 1;
    return 1;
}

b32 plugin_start_all(PluginRegistry* r) {
    ASSERT(r != NULL);
    Plugin* order[PLUGIN_MAX_PLUGINS];
    const u32 n = reg_order(r, order);
    b32 ok = 1;
    for (u32 i = 0; i < n; ++i) {
        Plugin* p = order[i];
        if (p->started || __atomic_load_n(&p->faulted, __ATOMIC_ACQUIRE)) continue;
        b32 deps_ready = 1;
        for (u32 d = 0; d < p->dep_count; ++d) {
            Plugin* dep = plugin_find(r, p->dep_names[d]);
            if (dep == NULL) {
                char msg[192];
                snprintf(msg, sizeof msg, "%s: missing dependency '%s'", p->name,
                         p->dep_names[d]);
                reg_log(r, PLUGIN_LOG_ERROR, "plugin", msg);
                deps_ready = 0;
                break;
            }
            if (!dep->started) {
                char msg[192];
                snprintf(msg, sizeof msg, "%s: dependency '%s' did not start", p->name,
                         p->dep_names[d]);
                reg_log(r, PLUGIN_LOG_ERROR, "plugin", msg);
                deps_ready = 0;
                break;
            }
        }
        if (!deps_ready) {
            __atomic_store_n(&p->faulted, 1, __ATOMIC_RELEASE);
            ok = 0;
            continue;
        }
        if (!reg_init_one(r, p)) ok = 0;
    }
    return ok;
}

void plugin_update_all(PluginRegistry* r, ThreadCtx* ctx, f32 dt) {
    ASSERT(r != NULL);
    /* Deferred quarantine: a worker-side fault cannot touch the bus/services
       itself, so the frame thread unbinds it here. */
    for (u32 i = 0; i < r->count; ++i) {
        Plugin* p = r->plugins[i];
        if (__atomic_load_n(&p->needs_cleanup, __ATOMIC_ACQUIRE)) {
            reg_unbind(r, p);
            __atomic_store_n(&p->needs_cleanup, 0, __ATOMIC_RELEASE);
        }
    }
    Plugin* order[PLUGIN_MAX_PLUGINS];
    const u32 n = reg_order(r, order);
    for (u32 i = 0; i < n; ++i) {
        Plugin* p = order[i];
        if (!p->started || __atomic_load_n(&p->faulted, __ATOMIC_ACQUIRE)) continue;
        CallUpdate c;
        c.p = p;
        c.ctx = ctx;
        c.dt = dt;
        reg_call_soft(p, call_update_body, &c, "update");
        if (__atomic_load_n(&p->needs_cleanup, __ATOMIC_ACQUIRE)) {
            reg_unbind(r, p);
            __atomic_store_n(&p->needs_cleanup, 0, __ATOMIC_RELEASE);
        }
    }
}

/* Removes everything a plugin registered. Called before a reload and before an
   unload, so no callback can run against code that is about to go away. */
static void reg_unbind(PluginRegistry* r, Plugin* p) {
    if (r->cfg.events != NULL) event_unsubscribe_owner(r->cfg.events, p->owner);
    services_unregister_owner(r->services, p->owner);
    for (u32 i = 0; i < p->sub_count; ++i) p->subs[i].active = 0;
    p->sub_count = 0;
}

typedef struct BindingSnapshot {
    PluginSub subs[PLUGIN_MAX_SUBS];
    u32 sub_count;
    ServiceBindingSnapshot svc[PLUGIN_MAX_SERVICE_BINDINGS];
    u32 svc_count;
} BindingSnapshot;

MAYBE_UNUSED static b32 reg_snapshot_bindings(PluginRegistry* r, Plugin* p, BindingSnapshot* s) {
    mem_zero(s, sizeof *s);
    s->sub_count = p->sub_count;
    if (s->sub_count != 0) {
        mem_copy(s->subs, p->subs, (usize)s->sub_count * sizeof(PluginSub));
    }
    return services_snapshot_owner(r->services, p->owner, s->svc,
                                   PLUGIN_MAX_SERVICE_BINDINGS, &s->svc_count);
}

MAYBE_UNUSED static void reg_restore_bindings(PluginRegistry* r, Plugin* p, const BindingSnapshot* s) {
    for (u32 i = 0; i < PLUGIN_MAX_SUBS; ++i) p->subs[i].active = 0;
    if (s->sub_count != 0) {
        mem_copy(p->subs, s->subs, (usize)s->sub_count * sizeof(PluginSub));
    }
    p->sub_count = s->sub_count;
    for (u32 i = 0; i < p->sub_count; ++i) {
        PluginSub* sub = &p->subs[i];
        if (!sub->active || sub->type == NULL || r->cfg.events == NULL ||
            !event_subscribe(r->cfg.events, sub->type, api_event_trampoline, sub, p->owner)) {
            sub->active = 0;
        }
    }
    for (u32 i = 0; i < s->svc_count; ++i) {
        const ServiceBindingSnapshot* e = &s->svc[i];
        if (e->has_vtable) {
            (void)services_register(r->services, e->name, e->version, e->vtable, p->owner);
        }
        if (e->has_change) {
            (void)services_on_change(r->services, e->name, e->version, e->change,
                                     e->change_user, p->owner);
        }
    }
}

/* ---- reload ---- */

#if PLUGIN_HOT_RELOAD

/* The one copy-load-resolve path, shared by the first load and every reload:
   copy the DLL under a unique name (invariant 3), load the copy, resolve the
   export and validate the desc. On any failure the copy is removed and
   *copy_path is cleared, so the caller's cleanup is uniform. */
static Module* reg_load_copy(PluginRegistry* r, Str original, Str* copy_path,
                             PluginDesc** desc) {
    copy_path->ptr = NULL;
    copy_path->len = 0;
    Str path = make_copy_path(r->cfg.alloc, original, copy_tag(r));
    if (path.ptr == NULL) return NULL;
    if (!platform_fs_copy(original, path)) goto fail;
    Module* m = platform_dll_load(path);
    if (m == NULL) goto fail;
    *desc = module_desc(m);
    if (*desc == NULL) {
        platform_dll_unload(m);
        goto fail;
    }
    const char* err = desc_validate(*desc);
    if (err != NULL) {
        char msg[192];
        snprintf(msg, sizeof msg, "%.*s: %s", (int)original.len, original.ptr, err);
        reg_log(r, PLUGIN_LOG_ERROR, "plugin", msg);
        platform_dll_unload(m);
        goto fail;
    }
    *copy_path = path;
    return m;

fail:
    if (path.ptr != NULL) platform_fs_delete(path);
    str_free(r->cfg.alloc, path);
    return NULL;
}

/* Reload compatibility rules that do not need an ABI change: name and the
   dependency set identify the plugin across generations. */
static b32 reg_reload_identity_ok(const Plugin* p, const PluginDesc* d) {
    if (d->name == NULL || strcmp(p->name, d->name) != 0) return 0;
    u32 i = 0;
    for (; i < PLUGIN_MAX_DEPS; ++i) {
        const char* dep = d->deps[i];
        if (dep == NULL) break;
        if (i >= p->dep_count || strcmp(p->dep_names[i], dep) != 0) return 0;
    }
    if (i != p->dep_count) return 0;
    return 1;
}

b32 plugin_reload(PluginRegistry* r, Plugin* p, ThreadCtx* ctx) {
    ASSERT(r != NULL && p != NULL);
    if (p->is_static || p->module == NULL) return 0; /* static plugins do not reload */

    const i64 mtime_before = platform_fs_mtime_ns(p->original);
    Str copy_path;
    copy_path.ptr = NULL;
    copy_path.len = 0;
    PluginDesc* new_desc = NULL;
    Module* new_module = reg_load_copy(r, p->original, &copy_path, &new_desc);
    if (new_module == NULL) {
        char msg[192];
        snprintf(msg, sizeof msg, "%s: reload could not load a new copy", p->name);
        reg_log(r, PLUGIN_LOG_WARN, "plugin", msg);
        return 0;
    }
    if (!reg_reload_identity_ok(p, new_desc)) {
        char msg[192];
        snprintf(msg, sizeof msg, "%s: reload changed plugin name or dependencies", p->name);
        reg_log(r, PLUGIN_LOG_ERROR, "plugin", msg);
        platform_dll_unload(new_module);
        platform_fs_delete(copy_path);
        str_free(r->cfg.alloc, copy_path);
        return 0;
    }

    const usize new_state_size = new_desc->state_size;
    void* new_state = NULL;
    void* old_copy = NULL;
    if (new_state_size != 0) {
        new_state = mem_alloc(r->cfg.alloc, new_state_size, 16);
        if (new_state == NULL) goto fail_pre;
        mem_zero(new_state, new_state_size);
        if (new_state_size == p->state_size && p->state != NULL) {
            mem_copy(new_state, p->state, new_state_size);
        }
    }
    /* Pass a copy of the live state to migrate/on_reload: a failing call may
       have modified old_state, and rollback still needs the exact pre-reload
       state. The live buffer is only replaced after full success. */
    if (p->state_size != 0) {
        old_copy = mem_alloc(r->cfg.alloc, p->state_size, 16);
        if (old_copy == NULL) goto fail_pre;
        mem_copy(old_copy, p->state, p->state_size);
    }

    BindingSnapshot old_bind;
    if (!reg_snapshot_bindings(r, p, &old_bind)) goto fail_pre;

    /* Cancel and drain the old generation's jobs before its module can go. */
    __atomic_store_n(&p->cancelling, 1, __ATOMIC_RELEASE);
    if (r->cfg.jobs != NULL) {
        jobs_wait_idle(r->cfg.jobs, ctx != NULL ? ctx : platform_thread_ctx());
    }

    /* Old bindings leave the bus/services now; they are in old_bind for a
       rollback. New bindings registered by on_reload use the same owner. */
    reg_unbind(r, p);

    PluginDesc* old_desc = p->desc;
    Module* old_module = p->module;
    Str old_path = p->path;
    const u32 old_version = p->version;
    const b32 old_copy_path = p->path_is_copy;
    const b32 old_faulted = __atomic_load_n(&p->faulted, __ATOMIC_ACQUIRE);
    const b32 old_cleanup = __atomic_load_n(&p->needs_cleanup, __ATOMIC_ACQUIRE);
    const b32 old_started = p->started;
    const usize old_state_size = p->state_size;
    void* old_state_ptr = p->state;

    p->desc = new_desc;
    p->module = new_module;
    p->path = copy_path;
    p->path_is_copy = 1;
    p->version = new_desc->version;
    p->state = new_state;
    p->state_size = new_state_size;
    __atomic_store_n(&p->faulted, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&p->cancelling, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&p->needs_cleanup, 0, __ATOMIC_RELEASE);
    api_create(p);

    b32 ok = 1;
    if (new_desc->version != old_version) {
        if (new_desc->migrate == NULL) {
            reg_log(r, PLUGIN_LOG_ERROR, "plugin", "version changed but no migrate function");
            ok = 0;
        } else {
            CallMigrate m;
            m.p = p;
            m.old_state = old_copy;
            m.old_version = old_version;
            m.new_state = new_state;
            ok = reg_call_soft(p, call_migrate_body, &m, "migrate");
        }
    }
    if (ok) {
        if (new_desc->on_reload == NULL) {
            reg_log(r, PLUGIN_LOG_ERROR, "plugin", "plugin has no on_reload");
            ok = 0;
        } else {
            CallInit c;
            c.p = p;
            c.state = new_state;
            c.old_state = old_copy;
            ok = reg_call_soft(p, call_on_reload_body, &c, "on_reload");
        }
    }

    if (!ok) {
        /* Cancel/drain anything the failed new module submitted, then remove
           its bindings before its module and state are freed. */
        __atomic_store_n(&p->cancelling, 1, __ATOMIC_RELEASE);
        if (r->cfg.jobs != NULL) {
            jobs_wait_idle(r->cfg.jobs, ctx != NULL ? ctx : platform_thread_ctx());
        }
        reg_unbind(r, p);

        p->desc = old_desc;
        p->module = old_module;
        p->path = old_path;
        p->path_is_copy = old_copy_path;
        p->version = old_version;
        p->state = old_state_ptr;
        p->state_size = old_state_size;
        p->started = old_started;
        __atomic_store_n(&p->faulted, old_faulted, __ATOMIC_RELEASE);
        __atomic_store_n(&p->needs_cleanup, old_cleanup, __ATOMIC_RELEASE);
        __atomic_store_n(&p->cancelling, 0, __ATOMIC_RELEASE);
        api_create(p);
        reg_restore_bindings(r, p, &old_bind);

        if (new_state != NULL) mem_free(r->cfg.alloc, new_state, new_state_size, 16);
        if (old_copy != NULL) mem_free(r->cfg.alloc, old_copy, old_state_size, 16);
        platform_dll_unload(new_module);
        platform_fs_delete(copy_path);
        str_free(r->cfg.alloc, copy_path);
        reg_log(r, PLUGIN_LOG_WARN, "plugin", "reload rolled back");
        return 0;
    }

    /* Commit: the new state replaces the live one, its bindings are live, and
       only now is the old module unloaded. */
    if (old_copy != NULL) mem_free(r->cfg.alloc, old_copy, old_state_size, 16);
    if (old_state_ptr != NULL) mem_free(r->cfg.alloc, old_state_ptr, old_state_size, 16);
    __atomic_store_n(&p->needs_cleanup, 0, __ATOMIC_RELEASE);
    if (old_module != NULL) platform_dll_unload(old_module);
    if (old_copy_path) platform_fs_delete(old_path);
    str_free(r->cfg.alloc, old_path);
    p->mtime_ns = mtime_before >= 0 ? (u64)mtime_before : 0;
    ++p->gen;
    ++r->reloads;
    return 1;

fail_pre:
    if (old_copy != NULL) mem_free(r->cfg.alloc, old_copy, p->state_size, 16);
    if (new_state != NULL) mem_free(r->cfg.alloc, new_state, new_state_size, 16);
    platform_dll_unload(new_module);
    platform_fs_delete(copy_path);
    str_free(r->cfg.alloc, copy_path);
    return 0;
}

u32 plugin_reload_check(PluginRegistry* r, ThreadCtx* ctx) {
    ASSERT(r != NULL);
    const u64 now = platform_time_ns();
    const u64 poll_ns = (u64)PLUGIN_RELOAD_POLL_MS * 1000000ull;
    if (r->last_poll_ns != 0 && now - r->last_poll_ns < poll_ns) return 0;
    r->last_poll_ns = now;

    u32 reloaded = 0;
    for (u32 i = 0; i < r->count; ++i) {
        Plugin* p = r->plugins[i];
        if (p->is_static || p->module == NULL) continue;
        const i64 m = platform_fs_mtime_ns(p->original);
        if (m < 0 || (u64)m == p->mtime_ns) continue;
        if (plugin_reload(r, p, ctx)) ++reloaded;
    }
    return reloaded;
}

#endif /* PLUGIN_HOT_RELOAD */

#if !PLUGIN_HOT_RELOAD
/* Static-plugin build: the public hot-reload entry points exist as refusals so
   a host compiled against the same header links without dead declarations. */
Plugin* plugin_load(PluginRegistry* r, Str path) {
    (void)r;
    (void)path;
    return NULL;
}

u32 plugin_reload_check(PluginRegistry* r, ThreadCtx* ctx) {
    (void)r;
    (void)ctx;
    return 0;
}

b32 plugin_reload(PluginRegistry* r, Plugin* p, ThreadCtx* ctx) {
    (void)r;
    (void)ctx;
    (void)p;
    return 0;
}
#endif

/* ---- unload ---- */

void plugin_unload(PluginRegistry* r, Plugin* p) {
    ASSERT(r != NULL && p != NULL);
    /* A queued job's trampoline reads live/cancelling before calling plugin
       code. Cancel first, drain the owner pool, then free the record; a
       context is only an optimization for helping, the workers still drain. */
    __atomic_store_n(&p->live, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&p->cancelling, 1, __ATOMIC_RELEASE);
    ThreadCtx* ctx = platform_thread_ctx();
    if (r->cfg.jobs != NULL) jobs_wait_idle(r->cfg.jobs, ctx);
    if (p->started && !__atomic_load_n(&p->faulted, __ATOMIC_ACQUIRE) && p->desc != NULL) {
        reg_call_soft(p, call_shutdown_body, p, "shutdown");
    }
    reg_unbind(r, p);
    if (p->module != NULL) platform_dll_unload(p->module);
    p->module = NULL;
    if (p->path_is_copy) (void)platform_fs_delete(p->path);

    for (u32 i = 0; i < r->count; ++i) {
        if (r->plugins[i] == p) {
            for (u32 k = i; k + 1 < r->count; ++k) r->plugins[k] = r->plugins[k + 1];
            --r->count;
            break;
        }
    }
    reg_free_plugin(r, p);
}

void plugin_unload_all(PluginRegistry* r) {
    ASSERT(r != NULL);
    /* Shutdown in reverse dependency order: dependents release services and
       callbacks before the providers they rely on go away. */
    Plugin* order[PLUGIN_MAX_PLUGINS];
    const u32 n = reg_order(r, order);
    for (u32 i = n; i > 0; --i) plugin_unload(r, order[i - 1]);
}

/* ---- queries ---- */

Services* plugin_registry_services(PluginRegistry* r) { return r != NULL ? r->services : NULL; }

Plugin* plugin_find(PluginRegistry* r, const char* name) {    if (r == NULL || name == NULL) return NULL;
    for (u32 i = 0; i < r->count; ++i) {
        if (strcmp(r->plugins[i]->name, name) == 0) return r->plugins[i];
    }
    return NULL;
}

const char* plugin_name(const Plugin* p) { return p != NULL ? p->name : ""; }
u32 plugin_version(const Plugin* p) { return p != NULL ? p->version : 0; }
b32 plugin_faulted(const Plugin* p) { return p != NULL ? p->faulted : 0; }
void* plugin_state(Plugin* p) { return p != NULL ? p->state : NULL; }
u32 plugin_count(const PluginRegistry* r) { return r != NULL ? r->count : 0; }
EngineAPI* plugin_api(Plugin* p) { return p != NULL ? &p->api : NULL; }

void plugin_stats(const PluginRegistry* r, PluginStats* out) {
    ASSERT(r != NULL && out != NULL);
    mem_zero(out, sizeof *out);
    out->plugins = r->count;
    for (u32 i = 0; i < r->count; ++i) {
        if (r->plugins[i]->started) ++out->started;
        if (r->plugins[i]->faulted) ++out->faulted;
        if (r->plugins[i]->module != NULL) ++out->modules_live;
    }
    out->reloads = r->reloads;
    out->services = services_count(r->services);
}
