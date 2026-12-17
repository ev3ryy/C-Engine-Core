#define _GNU_SOURCE

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "base/assert.h"
#include "platform/vm.h"

/* mmap/mprotect mirror of win32/vm.c. Decommit is mprotect back to PROT_NONE:
   the address space stays reserved and the next commit re-faults the pages in,
   which is the same behavior VirtualFree(MEM_DECOMMIT) gives. */

u32 vm_page_size(void) {
    const long p = sysconf(_SC_PAGESIZE);
    return p > 0 ? (u32)p : 4096u;
}

static usize vm_round_granule(usize n) {
    return (n + (VM_GRANULE - 1)) & ~(usize)(VM_GRANULE - 1);
}

b32 vm_reserve(VmRegion* r, usize reserve) {
    if (reserve == 0) reserve = VM_GRANULE;
    reserve = vm_round_granule(reserve);
    void* p = mmap(NULL, reserve, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return 0;
    r->base = p;
    r->reserve = reserve;
    r->committed = 0;
    return 1;
}

b32 vm_commit(VmRegion* r, usize offset, usize len) {
    ASSERT(r->base != NULL);
    ASSERT(offset <= r->reserve && len <= r->reserve - offset);
    offset &= ~(usize)(VM_GRANULE - 1);
    const usize end = vm_round_granule(offset + len);
    len = end - offset;
    if (len == 0) return 1;
    if (mprotect((u8*)r->base + offset, len, PROT_READ | PROT_WRITE) != 0) return 0;
    if (end > r->committed) r->committed = end;
    return 1;
}

b32 vm_decommit(VmRegion* r, usize offset, usize len) {
    ASSERT(r->base != NULL);
    ASSERT(offset <= r->reserve && len <= r->reserve - offset);
    offset &= ~(usize)(VM_GRANULE - 1);
    len = vm_round_granule(offset + len) - offset;
    if (len == 0) return 1;
    if (mprotect((u8*)r->base + offset, len, PROT_NONE) != 0) return 0;
    /* Return the pages to the kernel now rather than at the next commit: the
       decommit exists to give memory back. */
    madvise((u8*)r->base + offset, len, MADV_DONTNEED);
    if (offset + len >= r->committed) r->committed = offset;
    return 1;
}

void vm_release(VmRegion* r) {
    ASSERT(r->base != NULL);
    VERIFY(munmap(r->base, r->reserve) == 0);
    r->base = NULL;
    r->reserve = 0;
    r->committed = 0;
}

/* /proc/self/maps lists every mapping with its permission bits; summing the
   lines that fall inside the region gives the committed bytes the same way
   VirtualQuery does on Windows. */
b32 vm_query(const VmRegion* r, VmStats* out) {
    ASSERT(r->base != NULL && out != NULL);
    out->reserved = 0;
    out->committed = 0;

    FILE* f = fopen("/proc/self/maps", "r");
    if (f == NULL) {
        out->reserved = r->reserve;
        out->committed = r->committed;
        return 0;
    }
    const u64 lo = (u64)(uintptr_t)r->base;
    const u64 hi = lo + r->reserve;
    char line[512];
    while (fgets(line, sizeof line, f) != NULL) {
        unsigned long long a = 0;
        unsigned long long b = 0;
        char perms[8] = { 0 };
        if (sscanf(line, "%llx-%llx %7s", &a, &b, perms) != 3) continue;
        if (b <= lo || a >= hi) continue; /* outside the region */
        const u64 s = a < lo ? lo : a;
        const u64 e = b > hi ? hi : b;
        out->reserved += (usize)(e - s);
        if (perms[0] == 'r' && perms[1] == 'w') out->committed += (usize)(e - s);
    }
    fclose(f);
    return 1;
}
