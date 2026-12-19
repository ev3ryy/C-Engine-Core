#include <windows.h>
#include <psapi.h>

#include <string.h>

#include "alloc/alloc.h"
#include "base/mem.h"
#include "host/engine.h"
#include "platform/platform.h"
#include "tests/bench/bench.h"

/* M9 release benchmark: the release exe
   stays in the hundreds of KB and initial committed memory in the few-MB
   range. The exe is the static-plugin release host that `build release`
   produces; this binary measures it and the engine it starts. */

typedef BOOL (WINAPI *GetProcessMemoryInfoFn)(HANDLE, PROCESS_MEMORY_COUNTERS*, DWORD);

static b32 process_memory_kb(f64* commit_kb, f64* working_kb) {
    HMODULE psapi = LoadLibraryA("psapi.dll");
    if (psapi == NULL) return 0;
    FARPROC p = GetProcAddress(psapi, "GetProcessMemoryInfo");
    if (p == NULL) {
        FreeLibrary(psapi);
        return 0;
    }
    GetProcessMemoryInfoFn fn = NULL;
    mem_copy(&fn, &p, sizeof fn);
    PROCESS_MEMORY_COUNTERS pmc;
    memset(&pmc, 0, sizeof pmc);
    const b32 ok = fn(GetCurrentProcess(), &pmc, (DWORD)sizeof pmc) != 0;
    if (ok) {
        *commit_kb = (f64)pmc.PagefileUsage / 1024.0;
        *working_kb = (f64)pmc.WorkingSetSize / 1024.0;
    }
    FreeLibrary(psapi);
    return ok;
}

static u64 file_bytes(const char* path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &d)) return 0;
    return ((u64)d.nFileSizeHigh << 32) | (u64)d.nFileSizeLow;
}

static void report_value(const char* name, f64 value, const char* unit, f64 ref, f64 close) {
    const char* verdict = value <= ref ? "pass" : (value <= close ? "close" : "FAIL");
    printf("%-28s %10.2f %-3s (ref %.0f %s)  %s\n", name, value, unit, ref, unit, verdict);
    fflush(stdout);
}

int main(void) {
    platform_init();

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
    cfg.with_jobs = 0; /* the shipping host keeps the pool opt-in */
    cfg.with_prof = PROF_ENABLED ? 1 : 0; /* same host config as host/main.c */
    if (!engine_init(&eng, &cfg)) return 1;

    extern PluginDesc* plugin_get_desc(void);
    if (plugin_add_static(eng.plugins, plugin_get_desc()) != NULL) {
        (void)plugin_start_all(eng.plugins);
    }

    f64 commit_kb = 0.0;
    f64 working_kb = 0.0;
    const b32 have_mem = process_memory_kb(&commit_kb, &working_kb);

    plugin_update_all(eng.plugins, NULL, 0.016f);
    engine_shutdown(&eng);
    platform_shutdown();

    const u64 exe = file_bytes("build/release/engine.exe");
    report_value("release exe size", (f64)exe / 1024.0, "KB", 512.0, 1024.0);
    if (have_mem) {
        report_value("initial committed memory", commit_kb / 1024.0, "MB", 8.0, 16.0);
        printf("initial working set           %10.2f MB\n", working_kb / 1024.0);
    } else {
        printf("initial committed memory: GetProcessMemoryInfo unavailable\n");
    }

    b32 clean = 1;
    for (u32 i = 0; i < SUBSYSTEMS; ++i) {
        if (st[i].allocs != st[i].frees || st[i].committed != 0) clean = 0;
    }
    if (!clean) printf("bench_release: allocator leak after shutdown\n");
    return clean ? 0 : 1;
}
