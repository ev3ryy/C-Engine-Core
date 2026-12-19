#include "plugin/plugin.h"

#include <string.h>

#include "alloc/alloc.h"
#include "base/str.h"
#include "core/events.h"
#include "platform/platform.h"
#include "tests/bench/bench.h"

/* Benchmark: hot reload without a compilation, against
   the performance reference's "< ~100-200 ms".

   The measured operation is one full plugin_reload of the demo DLL: copy the
   module under a unique name, load it, run on_reload, unload the old copy and
   delete its file. That is the whole reload path except the compiler, which is
   exactly what the threshold is about.

   The bench binary does not link tests/test_alloc.c, so it carries the
   vm-backed allocator from alloc/alloc.h. The demo DLL must be built first;
   build.c does that before it links this binary. */

#define DEMO_DLL "build/release/plugins/demo.dll"

typedef struct ReloadArg {
    PluginRegistry* reg;
    Plugin*         plugin;
    ThreadCtx*      ctx;
    b32             ok;
} ReloadArg;

/* Rewrites the file with the same bytes: a new mtime for the registry to see. */
static void touch_dll(Allocator* a) {
    Span data;
    if (!platform_fs_read_all(str_from_cstr(DEMO_DLL), a, &data)) return;
    platform_fs_write_all(str_from_cstr(DEMO_DLL), data);
    mem_free(a, data.ptr, data.len + 1, 16);
}

static void bench_reload(void* arg, usize iters) {
    ReloadArg* r = (ReloadArg*)arg;
    AllocVmStats vst;
    Allocator tmp = alloc_vm_create(&vst);
    r->ok = 1;
    for (usize i = 0; i < iters; ++i) {
        touch_dll(&tmp);
        if (!plugin_reload(r->reg, r->plugin, r->ctx)) r->ok = 0;
    }
}

int main(void) {
    AllocVmStats vst;
    Allocator a = alloc_vm_create(&vst);
    alloc_vm_tag(&a, "bench");

    ThreadCtx ctx;
    if (!thread_ctx_init(&ctx, 0, 1 << 16, 1 << 16)) return 1;
    platform_thread_ctx_set(&ctx);

    PluginConfig pc;
    memset(&pc, 0, sizeof pc);
    pc.alloc = &a;
    PluginRegistry* reg = plugin_registry_create(&pc);
    if (reg == NULL) return 1;

    Plugin* p = plugin_load(reg, str_from_cstr(DEMO_DLL));
    if (p == NULL) {
        printf("bench_plugin: cannot load %s (build.c builds it first)\n", DEMO_DLL);
        fflush(stdout);
        return 1;
    }
    if (!plugin_start_all(reg)) {
        printf("bench_plugin: the demo plugin failed to start\n");
        fflush(stdout);
        return 1;
    }

    ReloadArg arg;
    arg.reg = reg;
    arg.plugin = p;
    arg.ctx = &ctx;
    arg.ok = 1;

    /* A reload costs tens of milliseconds (a DLL load dominates), so the
       iteration count is small and the threshold is in ms, not ns: 150 ms is
       the middle of the performance reference's 100-200 ms band. */
    printf("hot reload, no compilation       ");
    {
        const u64 t0 = platform_time_ns();
        bench_reload(&arg, 5);
        const u64 t1 = platform_time_ns();
        const f64 ms = (f64)(t1 - t0) / 5000000.0;
        const char* verdict = ms <= 150.0 ? "pass" : (ms <= 300.0 ? "close" : "FAIL");
        printf("%10.2f ms/op  (ref 100-200 ms)  %s\n", ms, verdict);
        if (!arg.ok) printf("  (a reload failed; see the log above)\n");
    }

    PluginStats st;
    plugin_stats(reg, &st);
    printf("reloads: %u  modules live: %u\n", (unsigned)st.reloads, (unsigned)st.modules_live);
    return arg.ok && st.modules_live == 1 && st.reloads == 5 ? 0 : 1;

    plugin_registry_destroy(reg);
    thread_ctx_destroy(&ctx);
    alloc_vm_report(&a);
    return arg.ok ? 0 : 1;
}
