#include "platform/vm.h"

#include <windows.h>

#include "base/assert.h"

/* M2 extends M1's vm with exact commit accounting (ROADMAP M2 step 3): the
   region now tracks its committed prefix, so tests can compare what the
   allocators believe against what the OS granted (vm_query). */

u32 vm_page_size(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (u32)si.dwPageSize;
}

static usize vm_round_granule(usize n) {
    return (n + (VM_GRANULE - 1)) & ~(usize)(VM_GRANULE - 1);
}

/* The base is rounded up, never down: a region must never claim bytes outside
   the reservation VirtualAlloc actually granted. */
b32 vm_reserve(VmRegion* r, usize reserve) {
    if (reserve == 0) reserve = VM_GRANULE;
    reserve = vm_round_granule(reserve);
    void* p = VirtualAlloc(NULL, reserve, MEM_RESERVE, PAGE_NOACCESS);
    if (p == NULL) return 0;
    r->base = p;
    r->reserve = reserve;
    r->committed = 0;
    return 1;
}

static usize vm_commit_end(usize offset, usize len) {
    return vm_round_granule(offset + len);
}

b32 vm_commit(VmRegion* r, usize offset, usize len) {
    ASSERT(r->base != NULL);
    ASSERT(offset <= r->reserve && len <= r->reserve - offset);
    offset &= ~(usize)(VM_GRANULE - 1);
    const usize end = vm_commit_end(offset, len);
    len = end - offset;
    if (len == 0) return 1;
    if (VirtualAlloc((u8*)r->base + offset, len, MEM_COMMIT, PAGE_READWRITE) == NULL) return 0;
    if (end > r->committed) r->committed = end;
    return 1;
}

/* Decommit drops the pages back to reserved state; the reserved address space
   stays, so a later commit costs no page-table churn beyond the fault. */
b32 vm_decommit(VmRegion* r, usize offset, usize len) {
    ASSERT(r->base != NULL);
    ASSERT(offset <= r->reserve && len <= r->reserve - offset);
    offset &= ~(usize)(VM_GRANULE - 1);
    len = vm_round_granule(offset + len) - offset;
    if (len == 0) return 1;
    if (VirtualFree((u8*)r->base + offset, len, MEM_DECOMMIT) == 0) return 0;
    if (offset + len >= r->committed) r->committed = offset;
    return 1;
}

void vm_release(VmRegion* r) {
    ASSERT(r->base != NULL);
    VERIFY(VirtualFree(r->base, 0, MEM_RELEASE) != 0);
    r->base = NULL;
    r->reserve = 0;
    r->committed = 0;
}

b32 vm_query(const VmRegion* r, VmStats* out) {
    ASSERT(r->base != NULL);
    ASSERT(out != NULL);
    out->reserved = 0;
    out->committed = 0;

    MEMORY_BASIC_INFORMATION mbi;
    const u8* p = (const u8*)r->base;
    const u8* end = p + r->reserve;
    while (p < end) {
        if (VirtualQuery(p, &mbi, sizeof mbi) == 0) return 0;
        /* A region never spans another reservation, so the walk ends at end. */
        if (mbi.State == MEM_COMMIT) out->committed += (usize)mbi.RegionSize;
        out->reserved += (usize)mbi.RegionSize;
        p += mbi.RegionSize;
    }
    return 1;
}
