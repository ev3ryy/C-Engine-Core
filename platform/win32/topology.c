#include <windows.h>

#include "base/assert.h"
#include "base/compiler.h"
#include "platform/platform.h"

/* CPU topology via GetLogicalProcessorInformationEx (ROADMAP M2 step 6):
   physical and logical counts, and the efficiency-class mask hybrid CPUs need
   so background work can be kept off P-cores (ARCHITECTURE section 2). */

#define TOPO_MAX_CORES 256

typedef struct CoreRec {
    BYTE eff_class;
    WORD group;
    KAFFINITY mask;
} CoreRec;

typedef struct TopoState {
    CpuInfo info;
    b32     loaded;
} TopoState;

static TopoState g_topo; /* filled once; CPU hot-plug is not a target */

/* Walks the core records and records each core's efficiency class; the
   smallest class is the highest-performance core, so everything above it is an
   E-core. The mask covers logical CPUs 0..63 only; cores beyond the first
   processor group stay unmarked, and job placement (M5) treats them as equal. */
static void topo_cores(const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* buf, DWORD len) {
    CoreRec cores[TOPO_MAX_CORES];
    u32 n = 0;
    const u8* p = (const u8*)buf;
    while (p < (const u8*)buf + len && n < TOPO_MAX_CORES) {
        const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* e =
            (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)p;
        cores[n].eff_class = e->Processor.EfficiencyClass;
        cores[n].group = e->Processor.GroupCount > 0 ? e->Processor.GroupMask[0].Group : 0;
        cores[n].mask = e->Processor.GroupCount > 0 ? e->Processor.GroupMask[0].Mask : 0;
        ++n;
        p += e->Size;
    }
    g_topo.info.physical = n;

    BYTE best = 0;
    for (u32 i = 0; i < n; ++i) {
        if (i == 0 || cores[i].eff_class < best) best = cores[i].eff_class;
    }
    for (u32 i = 0; i < n; ++i) {
        if (cores[i].eff_class <= best) continue;
        for (u32 b = 0; b < 64; ++b) {
            if (cores[i].mask & ((KAFFINITY)1 << b)) {
                const u32 idx = (u32)cores[i].group * 64u + b;
                if (idx < 64) g_topo.info.efficiency_mask |= (u64)1 << idx;
            }
        }
    }
}

static void topo_load(void) {
    memset(&g_topo.info, 0, sizeof g_topo.info);
    g_topo.loaded = 1;

    static const LOGICAL_PROCESSOR_RELATIONSHIP kinds[] = {
        RelationProcessorCore,
        RelationGroup,
    };
    for (size_t k = 0; k < ARRAY_COUNT(kinds); ++k) {
        DWORD len = 0;
        if (GetLogicalProcessorInformationEx(kinds[k], NULL, &len)) continue;
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) continue;

        void* buf = HeapAlloc(GetProcessHeap(), 0, len);
        if (buf == NULL) continue;
        if (!GetLogicalProcessorInformationEx(kinds[k],
                                              (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)buf, &len)) {
            HeapFree(GetProcessHeap(), 0, buf);
            continue;
        }

        if (kinds[k] == RelationProcessorCore) {
            topo_cores((const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)buf, len);
        } else {
            const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* e =
                (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)buf;
            u32 total = 0;
            for (WORD gi = 0; gi < e->Group.ActiveGroupCount; ++gi) {
                total += e->Group.GroupInfo[gi].ActiveProcessorCount;
            }
            g_topo.info.logical = total;
        }
        HeapFree(GetProcessHeap(), 0, buf);
    }

    if (g_topo.info.logical == 0) {
        g_topo.info.logical = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    }
    if (g_topo.info.physical == 0) g_topo.info.physical = g_topo.info.logical;
}

CpuInfo platform_cpu_info(void) {
    if (!g_topo.loaded) topo_load();
    return g_topo.info;
}
