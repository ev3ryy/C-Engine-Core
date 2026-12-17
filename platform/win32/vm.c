#include "platform/vm.h"

#include <windows.h>

#include "base/assert.h"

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
    return 1;
}

b32 vm_commit(VmRegion* r, usize offset, usize len) {
    ASSERT(r->base != NULL);
    ASSERT(offset <= r->reserve && len <= r->reserve - offset);
    offset &= ~(usize)(VM_GRANULE - 1);
    len = vm_round_granule(offset + len) - offset;
    return VirtualAlloc((u8*)r->base + offset, len, MEM_COMMIT, PAGE_READWRITE) != NULL;
}

/* Decommit drops the pages back to reserved state; the reserved address space
   stays, so a later commit costs no page-table churn beyond the fault. */
b32 vm_decommit(VmRegion* r, usize offset, usize len) {
    ASSERT(r->base != NULL);
    ASSERT(offset <= r->reserve && len <= r->reserve - offset);
    offset &= ~(usize)(VM_GRANULE - 1);
    len = vm_round_granule(offset + len) - offset;
    if (len == 0) return 1;
    return VirtualFree((u8*)r->base + offset, len, MEM_DECOMMIT) != 0;
}

void vm_release(VmRegion* r) {
    ASSERT(r->base != NULL);
    VERIFY(VirtualFree(r->base, 0, MEM_RELEASE) != 0);
    r->base = NULL;
    r->reserve = 0;
}
