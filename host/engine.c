#include "host/engine.h"

#include "base/assert.h"
#include "base/mem.h"
#include "core/profiler.h"
#include "host/log.h"

/* The Engine is the one host-owned aggregate. It exists so the loop and the
   plugin registry share the same bus, pool and profiler instead of each owning
   a private copy.

   Creation order is the dependency order: allocator, then the bus and the job
   pool (a plugin's init may post or submit), then the profiler, then the
   registry that hands all of them to plugins through EngineAPI. */

static void engine_log_plugin(u32 level, const char* channel, const char* msg, void* user) {
    (void)user;
    log_msg((LogLevel)level, channel != NULL ? channel : "plugin", "%s", msg != NULL ? msg : "");
}

b32 engine_init(Engine* e, const EngineConfig* cfg) {
    ASSERT(e != NULL && cfg != NULL && cfg->alloc != NULL);
    mem_zero(e, sizeof *e);
    e->alloc = cfg->alloc;
    Allocator* events_alloc = cfg->events_alloc != NULL ? cfg->events_alloc : cfg->alloc;
    Allocator* jobs_alloc = cfg->jobs_alloc != NULL ? cfg->jobs_alloc : cfg->alloc;
    Allocator* profiler_alloc = cfg->profiler_alloc != NULL ? cfg->profiler_alloc : cfg->alloc;
    Allocator* plugin_alloc = cfg->plugin_alloc != NULL ? cfg->plugin_alloc : cfg->alloc;

    e->events = events_init(events_alloc, NULL);
    if (e->events == NULL) goto fail;

    if (cfg->with_jobs) {
        const JobsConfig jc = jobs_config_default();
        e->jobs = jobs_init(jobs_alloc, &jc);
        if (e->jobs == NULL) goto fail;
    }

    if (cfg->with_prof) {
        const ProfConfig pc = prof_config_default();
        e->profiler = prof_init(profiler_alloc, &pc);
        if (e->profiler == NULL) goto fail;
    }

    PluginConfig pc;
    mem_zero(&pc, sizeof pc);
    pc.alloc = plugin_alloc;
    pc.events = e->events;
    pc.jobs = e->jobs;
    pc.profiler = e->profiler;
    pc.log = engine_log_plugin;
    pc.log_user = NULL;
    e->plugins = plugin_registry_create(&pc);
    if (e->plugins == NULL) goto fail;
    return 1;

fail:
    engine_shutdown(e);
    return 0;
}

void engine_shutdown(Engine* e) {
    if (e == NULL) return;
    /* Plugins first: their shutdown may use services and the job pool, so the
       bus and the pool must outlive them. The caller detaches its main event
       and profiler contexts before this call. */
    if (e->plugins != NULL) plugin_registry_destroy(e->plugins);
    if (e->profiler != NULL) prof_shutdown(e->profiler);
    if (e->jobs != NULL) jobs_shutdown(e->jobs);
    if (e->events != NULL) events_shutdown(e->events);
    mem_zero(e, sizeof *e);
}
