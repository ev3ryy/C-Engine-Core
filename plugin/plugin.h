#ifndef PLUGIN_PLUGIN_H
#define PLUGIN_PLUGIN_H

#include "base/allocator.h"
#include "base/compiler.h"
#include "base/types.h"
#include "platform/thread.h"

/* Plugin ABI, registry, services and hot reload.

   The ABI is pure C and a contract that must not be broken silently:
   EngineAPI and PluginDesc grow only by appending fields at the end, and any
   change bumps PLUGIN_API_VERSION and needs explicit user approval. The host
   checks api_version and struct_size at load and refuses a plugin built
   against another version instead of calling through a layout it does not
   know.

   A plugin exports exactly one symbol, plugin_get_desc. It does not link the
   core: everything it may do arrives through the EngineAPI table handed to it
   in init and on_reload. Its state lives in host memory (state_size bytes the
   registry allocates), never in plugin globals, and it must not store pointers
   to its own code or data there - those dangle after unload.

   Owner binding: every subscription, service and background job a plugin
   creates is recorded under its OwnerId, and the registry removes all of them
   before the module is unloaded or reloaded. init runs once, on first load;
   a reloaded plugin re-creates its bindings in on_reload. A failed reload is
   transactional: old state, module, fault flag, subscriptions, services and
   change hooks all remain live, and new bindings are removed before the
   failed module is unloaded. */

#define PLUGIN_API_VERSION 1u
#define PLUGIN_NAME_MAX 64
#define PLUGIN_MAX_DEPS 8
#define PLUGIN_MAX_PLUGINS 32
#define PLUGIN_MAX_SERVICES 64
#define PLUGIN_RELOAD_POLL_MS 250u /* mtime poll interval */

/* Log levels, matching host/log.h's LogLevel. plugin.c static-asserts that the
   two agree, so a plugin never includes a host header. */
#define PLUGIN_LOG_TRACE 0u
#define PLUGIN_LOG_DEBUG 1u
#define PLUGIN_LOG_INFO  2u
#define PLUGIN_LOG_WARN  3u
#define PLUGIN_LOG_ERROR 4u

/* Opaque to a plugin; the host includes the real headers. Repeated typedefs of
   the same type are legal C11, so both sides can name them. */
typedef struct Events Events;
typedef struct EventType EventType;
typedef struct Jobs Jobs;
typedef struct Profiler Profiler;
typedef u64 OwnerId;

/* A handler receives the payload only for the duration of the call. */
typedef void (*PluginEventFn)(ThreadCtx* ctx, const EventType* type, const void* payload,
                              void* user);

/* A stable reference to a service through double indirection: *slot is the
   provider's vtable, and a provider reload swaps it in place, so a reference
   taken before the reload resolves to the new vtable afterwards. A reference
   to a service that has not registered yet is legal and resolves once it
   does. */
typedef struct ServiceRef {
    void** slot;
} ServiceRef;

typedef struct EngineAPI EngineAPI;

/* The table a plugin receives. Every call takes the table itself so the host
   knows which plugin is calling: the owner id and the host pointer differ per
   plugin, and a plugin cannot forge either without corrupting its own call. */
struct EngineAPI {
    u32     api_version;
    u32     struct_size;
    OwnerId owner; /* this plugin's owner id */
    void*   host;  /* registry-private; plugins must not touch it */

    void (*log)(EngineAPI* api, u32 level, const char* channel, const char* msg);
    u16  (*prof_zone_id)(EngineAPI* api, const char* name);

    EventType* (*event_register)(EngineAPI* api, const char* name, usize size);
    b32 (*event_subscribe)(EngineAPI* api, EventType* t, PluginEventFn fn, void* user);
    void (*event_post)(EngineAPI* api, ThreadCtx* ctx, EventType* t, const void* payload);

    b32   (*service_register)(EngineAPI* api, const char* name, u32 version, void* vtable);
    b32   (*service_ref)(EngineAPI* api, const char* name, u32 version, ServiceRef* out);
    /* service_ref is the consumer path: it resolves to NULL until a provider
       registers, and follows a provider reload in place. service_register is
       the provider path. */

    /* Background work, bound to the plugin: the registry waits for it and the
       job sees api->job_cancelled before a reload. False when no job pool is
       installed or the queue is full; the plugin then runs the work inline. */
    b32 (*job_submit)(EngineAPI* api, void (*fn)(ThreadCtx*, void*), const void* payload,
                      usize size);
    b32 (*job_cancelled)(EngineAPI* api);
};

typedef struct PluginDesc {
    u32         api_version;
    u32         struct_size;
    const char* name; /* NUL-terminated; the host copies it */
    u32         version;
    usize       state_size;
    /* Names of plugins this one needs started first, NULL-terminated. A fixed
       array rather than a flexible member so the layout is checkable. */
    const char* deps[PLUGIN_MAX_DEPS];
    /* api and state are host memory; state is state_size zeroed bytes. */
    b32 (*init)(EngineAPI* api, void* state);
    b32 (*update)(ThreadCtx* ctx, void* state, f32 dt);
    void (*shutdown)(void* state);
    /* After a reload: old_state is the live state, new_state the replacement.
       Re-create the plugin's bindings here. Returning false rolls the reload
       back, so a failing on_reload must leave old_state usable. */
    b32 (*on_reload)(EngineAPI* api, void* old_state, void* new_state);
    /* old_version differs from version: fill new_state from old_state. */
    b32 (*migrate)(const void* old_state, u32 old_version, void* new_state);
} PluginDesc;

/* The version fields must stay first: a host that reads only the first 8 bytes
   of an unknown desc can still refuse it cleanly. */
STATIC_ASSERT(offsetof(PluginDesc, api_version) == 0, "api_version is first");
STATIC_ASSERT(offsetof(PluginDesc, struct_size) == 4, "struct_size follows api_version");
STATIC_ASSERT(offsetof(EngineAPI, api_version) == 0, "api_version is first");
STATIC_ASSERT(offsetof(EngineAPI, struct_size) == 4, "struct_size follows api_version");

/* `HOST_PLUGINS_STATIC` is defined on the host unity TU for a static-plugin
   exe (release): no DLL loading or reload code is compiled into that binary.
   The load/reload declarations remain and are satisfied by refusal stubs. */
#if !defined(HOST_PLUGINS_STATIC)
#define PLUGIN_HOT_RELOAD 1
#else
#define PLUGIN_HOT_RELOAD 0
#endif

#if defined(PLUGIN_STATIC)
#define PLUGIN_EXPORT
#elif defined(_WIN32)
#define PLUGIN_EXPORT __declspec(dllexport)
#else
#define PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

#if defined(PLUGIN_BUILD)
/* The one export. Declared here so a plugin TU has the prototype
   -Wmissing-prototypes wants; the host resolves it by name. */
PLUGIN_EXPORT PluginDesc* plugin_get_desc(void);
#endif

/* ---- registry ---- */

typedef struct PluginRegistry PluginRegistry;
typedef struct Plugin Plugin;
typedef struct Services Services;

typedef void (*PluginLogFn)(u32 level, const char* channel, const char* msg, void* user);

typedef struct PluginConfig {
    Allocator*  alloc;    /* required; backs the registry and every plugin state */
    Events*     events;   /* optional: event binding and owner cleanup */
    Jobs*       jobs;     /* optional: background job submission */
    Profiler*   profiler; /* optional: prof_zone_id */
    PluginLogFn log;      /* optional: registry and plugin diagnostics */
    void*       log_user;
} PluginConfig;

PluginRegistry* plugin_registry_create(const PluginConfig* cfg);
/* Unloads every plugin (shutdown, owner cleanup, module unload) first. */
void plugin_registry_destroy(PluginRegistry* r);

/* Loads the DLL, resolves plugin_get_desc and validates the ABI. init is not
   called yet. NULL on a load or validation failure. */
Plugin* plugin_load(PluginRegistry* r, Str path);
/* Registers a desc linked into the exe (static mode). Same validation. */
Plugin* plugin_add_static(PluginRegistry* r, const PluginDesc* desc);

/* Calls init on every plugin in dependency order. False when one failed; that
   plugin is marked faulted and skipped from then on. */
b32 plugin_start_all(PluginRegistry* r);

/* update in dependency order; a faulted plugin is skipped. */
void plugin_update_all(PluginRegistry* r, ThreadCtx* ctx, f32 dt);

/* The hot-reload check, called at the frame barrier and nowhere else
   (invariant 1). Polls mtimes at most every PLUGIN_RELOAD_POLL_MS and reloads
   what changed. Returns the number of plugins reloaded. */
u32 plugin_reload_check(PluginRegistry* r, ThreadCtx* ctx);

/* Reloads one plugin now, ignoring the poll interval. False on a failed
   reload, which rolls back state, module, fault flag and every binding. The
   check is for the frame barrier only; ctx helps drain owner jobs. */
b32 plugin_reload(PluginRegistry* r, Plugin* p, ThreadCtx* ctx);

/* Cancels and drains the plugin's jobs before unloading its code. ctx may be
   NULL when a context exists; the workers still drain the pool. */
void plugin_unload(PluginRegistry* r, Plugin* p);
void plugin_unload_all(PluginRegistry* r);

/* The registry's service table, for the host and for tests that need to
   inspect what plugins published. Plugins themselves go through EngineAPI. */
Services* plugin_registry_services(PluginRegistry* r);

Plugin*     plugin_find(PluginRegistry* r, const char* name);
const char* plugin_name(const Plugin* p);
u32         plugin_version(const Plugin* p);
b32         plugin_faulted(const Plugin* p);
void*       plugin_state(Plugin* p);
u32         plugin_count(const PluginRegistry* r);
/* The table this plugin was handed. The host reaches a plugin through it the
   same way the plugin's own code does; a plugin never needs this. */
EngineAPI*  plugin_api(Plugin* p);

typedef struct PluginStats {
    u32 plugins;
    u32 started;
    u32 faulted;
    u32 modules_live; /* loaded DLLs; static plugins are not counted */
    u32 reloads;
    u32 services;
} PluginStats;

void plugin_stats(const PluginRegistry* r, PluginStats* out);

/* ---- services ----
   name + version -> vtable. A provider registers under its owner; a consumer
   looks up once and keeps a ServiceRef. The registry is fixed-capacity, so a
   ServiceRef's slot never moves. */

typedef void (*ServiceChangeFn)(void* user, const char* name, u32 version, void* vtable);

Services* services_create(Allocator* a, u32 max);
void      services_destroy(Services* s);

/* A second registration of the same name+version by the same owner replaces
   the vtable (a reload); by another live owner it is refused. */
b32   services_register(Services* s, const char* name, u32 version, void* vtable, OwnerId owner);
void  services_unregister_owner(Services* s, OwnerId owner);
void* services_lookup(Services* s, const char* name, u32 version);
/* Fills out->slot; creates the slot when the service has no provider yet.
   False only when the table is full. */
b32   services_ref(Services* s, const char* name, u32 version, ServiceRef* out);
/* Called whenever the slot's vtable changes (register, replace, unregister).
   The callback is owner-bound and removed with the owner. */
b32   services_on_change(Services* s, const char* name, u32 version, ServiceChangeFn fn,
                         void* user, OwnerId owner);
u32   services_count(const Services* s);

/* Internal rollback snapshot: one entry per slot this owner provides or has
   a change hook on. Used by plugin reload to restore old bindings after a
   failed attempt without leaving new ones pointing into unloaded code. */
typedef struct ServiceBindingSnapshot {
    char           name[PLUGIN_NAME_MAX];
    u32            version;
    b32            has_vtable;
    void*          vtable;
    b32            has_change;
    ServiceChangeFn change;
    void*          change_user;
} ServiceBindingSnapshot;

b32 services_snapshot_owner(const Services* s, OwnerId owner, ServiceBindingSnapshot* out,
                            u32 cap, u32* out_count);

#endif
