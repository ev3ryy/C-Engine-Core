#ifndef ALLOC_ALLOC_H
#define ALLOC_ALLOC_H

#include "base/allocator.h"
#include "base/types.h"
#include "platform/vm.h"

/* The alloc module's single public header (CLAUDE.md section 4).

   Layering exception, approved before M1 (ROADMAP 1.7): the arena, the pool's
   guard pages and the vm allocator commit OS pages directly through
   platform/vm.h, so vm sits below the allocators instead of above them. */

/* ---- debug support (debug.c) ----
   Poisoned bytes catch use-after-free: through ASan's shadow when ASan is on,
   through a poison byte otherwise. Everything here compiles to nothing in
   release builds. */
#define DBG_POISON_BYTE 0xDD

void dbg_poison(void* p, usize n);
void dbg_unpoison(void* p, usize n);
/* ASan poisoning aligns ranges inward, so this checks the aligned cover. */
b32 dbg_is_poisoned(const void* p, usize n);
/* One report line on stdout; false while blocks are still live. Cold path. */
b32 dbg_report(const char* kind, const char* tag, usize live, usize bytes);

/* ---- vm allocator (alloc.c) ----
   Every request is rounded to a granule and reserved plus committed at once;
   the arena is the lazy alternative. This is the backing allocator for the
   heap, and what tests use when they want real OS pages. */
typedef struct AllocVmStats {
    usize reserved;  /* bytes reserved by live blocks */
    usize committed; /* bytes committed by live blocks (always equal) */
    usize allocs;
    usize frees;
    const char* tag;
} AllocVmStats;

Allocator alloc_vm_create(AllocVmStats* stats);
void      alloc_vm_tag(Allocator* a, const char* tag);
b32       alloc_vm_report(Allocator* a);

/* ---- arena (arena.c) ----
   Reserve once, bump-allocate, commit in 64 KB granules on demand
   (CLAUDE.md section 5). reset rewinds to a mark and decommits the waste
   beyond ARENA_KEEP_GRANULES once that much is idle, so a deep frame does not
   leave its pages committed forever. */
#define ARENA_KEEP_GRANULES 3

typedef struct Arena {
    VmRegion vm;
    usize    offset;    /* bump pointer */
    usize    committed; /* granule-aligned prefix that is committed */
} Arena;

b32   arena_init(Arena* a, usize reserve);
void  arena_destroy(Arena* a);
void* arena_alloc(Arena* a, usize size, usize align); /* NULL past the reservation */
usize arena_mark(const Arena* a);
void  arena_reset(Arena* a, usize mark);
usize arena_committed(const Arena* a);
usize arena_used(const Arena* a);

/* ---- scratch (scratch.c) ----
   Two arenas per thread against aliasing: nesting levels alternate, so an
   inner scope cannot hand out memory an outer scope still holds. */
#define SCRATCH_LEVELS 2

typedef struct Scratch {
    Arena arenas[SCRATCH_LEVELS];
    usize marks[SCRATCH_LEVELS];
    u32   depth;
} Scratch;

b32    scratch_init(Scratch* s, usize reserve);
void   scratch_destroy(Scratch* s);
/* Opens a nesting level; NULL when SCRATCH_LEVELS are already open. */
Arena* scratch_begin(Scratch* s);
/* Closes the innermost level: rewinds its arena and poisons the tail. */
void   scratch_end(Scratch* s);
u32    scratch_depth(const Scratch* s);

/* ---- frame (frame.c) ----
   The arena the host resets after the frame barrier. Jobs must never reset it;
   the job system (M5) adds the assertion that enforces this, the host is the
   only caller until then. */
typedef struct Frame { Arena arena; } Frame;

b32   frame_init(Frame* f, usize reserve);
void  frame_destroy(Frame* f);
void* frame_alloc(Frame* f, usize size, usize align);
void  frame_reset(Frame* f);

/* ---- pool (pool.c) ----
   Fixed-size blocks out of one reservation, free list kept in per-block
   headers. Guard mode commits one granule span per block and leaves a whole
   granule after it uncommitted, so a write past the payload faults. The
   payload ends on the last committed byte in both modes. Exhaustion is a NULL
   return, like every other backend. */
typedef struct Pool {
    VmRegion vm;
    usize    block_size;
    usize    payload_off;
    usize    stride;
    usize    count;
    usize    avail;
    usize    free_head;   /* 1-based block index, 0 = empty */
    b32      guard;
} Pool;

b32   pool_init(Pool* p, usize block_size, usize align, usize count, b32 guard);void  pool_destroy(Pool* p);
void* pool_alloc(Pool* p);
void  pool_free(Pool* p, void* block);
usize pool_avail(const Pool* p);
usize pool_block_size(const Pool* p);

/* ---- tlsf heap (tlsf.c) ----
   Two-level segregated fit: O(1) alloc/free for long-lived data, blocks split
   and coalesced, free blocks in per-class doubly linked lists. Requests above
   a fraction of the region go straight to the backing allocator (big blocks to
   vm). Payloads are HEAP_ALIGN aligned; larger alignments are satisfied by
   padding after the header. */
#define HEAP_FL_COUNT 48     /* covers sizes up to 2^47 bytes */
#define HEAP_SL_COUNT 8
#define HEAP_ALIGN 16        /* payload alignment inside the heap region */
#define HEAP_MAX_ALIGN 16    /* larger alignments go to the backing allocator */

typedef struct HeapBlock HeapBlock;

typedef struct Heap {
    VmRegion     vm;
    usize        region_size;
    usize        live;
    usize        live_bytes;
    usize        big_live;      /* blocks routed to the backing allocator */
    usize        big_bytes;
    u64          fl_map;        /* bit fl: some free block at fl */
    u32          sl_map[HEAP_FL_COUNT]; /* bit sl: some free block at (fl, sl) */
    HeapBlock*   lists[HEAP_FL_COUNT * HEAP_SL_COUNT];
    Allocator*   backing;
    const char*  tag;
} Heap;

b32       heap_init(Heap* h, Allocator* backing, usize reserve);
void      heap_destroy(Heap* h);
/* Sizes and alignments the heap cannot serve go to the backing allocator:
   larger than a quarter of the region, or alignment above HEAP_ALIGN. */
void*     heap_alloc(Heap* h, usize size, usize align);
void      heap_free(Heap* h, void* p, usize size);
void      heap_tag(Heap* h, const char* tag);
b32       heap_report(Heap* h);
/* The heap as an explicit Allocator, so base containers can use it. */
Allocator heap_as_allocator(Heap* h);

#endif
