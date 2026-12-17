#include "alloc/alloc.h"

#include "base/assert.h"

/* The frame arena. Only the host resets it, at the frame barrier, after every
   frame job has finished (ARCHITECTURE section 2 frame phases). Jobs do not
   even reach this API: frame_alloc is called with the ThreadCtx the host and
   main-thread callbacks hold. M5 adds the assertion that a job never resets. */

b32 frame_init(Frame* f, usize reserve) { return arena_init(&f->arena, reserve); }

void frame_destroy(Frame* f) { arena_destroy(&f->arena); }

void* frame_alloc(Frame* f, usize size, usize align) { return arena_alloc(&f->arena, size, align); }

void frame_reset(Frame* f) {
    /* The arena's reset keeps a few granules committed, so a frame that
       allocates about as much every time faults only once. */
    arena_reset(&f->arena, 0);
}
