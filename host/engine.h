#ifndef HOST_ENGINE_H
#define HOST_ENGINE_H

#include "base/allocator.h"
#include "base/types.h"
#include "core/events.h"
#include "jobs/jobs.h"
#include "platform/platform.h"
#include "plugin/plugin.h"

/* The host-owned Engine ties together the pieces a plugin can reach - the event
   bus, the job pool, the profiler and the plugin registry - and gives the loop
   a single object to hand to callbacks.

   The order of creation matters: the bus and the pool must exist before the
   registry, because a plugin's init may post events or submit jobs. */

typedef struct Engine {
    Allocator*     alloc;
    Events*        events;
    Jobs*          jobs;
    Profiler*      profiler;
    PluginRegistry* plugins;
} Engine;

typedef struct EngineConfig {
    Allocator* alloc;          /* required; fallback for every subsystem */
    /* Optional per-subsystem allocators: each one can carry its own tag and
       report. NULL means use `alloc`. */
    Allocator* events_alloc;
    Allocator* jobs_alloc;
    Allocator* profiler_alloc;
    Allocator* plugin_alloc;
    b32        with_jobs;      /* start a job pool (it spawns worker threads) */
    b32        with_prof;      /* create a profiler */
} EngineConfig;

/* Creates the subsystems in dependency order. Returns 0 on failure, having
   torn down whatever it created. */
b32  engine_init(Engine* e, const EngineConfig* cfg);
void engine_shutdown(Engine* e);

#endif
