#ifndef PLATFORM_VM_H
#define PLATFORM_VM_H

#include "base/types.h"

/* Address-space primitives. The arena reserves once and commits in VM_GRANULE
   chunks (CLAUDE.md section 5); the guard-page pool and the vm allocator use
   the same granularity so accounting stays exact (ROADMAP 1.7: vm ships with
   M1 because the arena cannot be written without it). */

#define VM_GRANULE (64 * 1024)

typedef struct VmRegion {
    void* base;      /* start of the reservation, VM_GRANULE-aligned */
    usize reserve;   /* bytes reserved, rounded up to the granule */
    usize committed; /* granule-aligned committed prefix, maintained here */
} VmRegion;

u32 vm_page_size(void);

b32 vm_reserve(VmRegion* r, usize reserve);

/* Commits/decommits [offset, offset+len) inside the reservation. Both round
   the range out to the granule; the caller owns all bookkeeping. */
b32 vm_commit(VmRegion* r, usize offset, usize len);
b32 vm_decommit(VmRegion* r, usize offset, usize len);

void vm_release(VmRegion* r);

/* Bytes actually committed, asked of the OS so the bookkeeping above can be
   checked against reality (M2 tests). */
typedef struct VmStats {
    usize reserved;
    usize committed;
} VmStats;

b32 vm_query(const VmRegion* r, VmStats* out);

#endif
