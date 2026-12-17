#include "alloc/alloc.h"

#include "base/assert.h"

/* Two arenas per thread, alternated by nesting depth (ROADMAP M1 step 4).
   The alternation is the point: memory handed out at level N is never reused
   at level N+2 while the level-N scope still holds it. alloc/scratch.c is the
   file ROADMAP calls scratch.c, under the module-prefixed name every core file
   uses. */

b32 scratch_init(Scratch* s, usize reserve) {
    s->depth = 0;
    for (u32 i = 0; i < SCRATCH_LEVELS; ++i) {
        s->marks[i] = 0;
        if (!arena_init(&s->arenas[i], reserve)) {
            for (u32 j = 0; j < i; ++j) arena_destroy(&s->arenas[j]);
            return 0;
        }
    }
    return 1;
}

void scratch_destroy(Scratch* s) {
    for (u32 i = 0; i < SCRATCH_LEVELS; ++i) arena_destroy(&s->arenas[i]);
    s->depth = 0;
}

Arena* scratch_begin(Scratch* s) {
    if (s->depth >= SCRATCH_LEVELS) return NULL; /* exhausted: the caller runs without */
    Arena* a = &s->arenas[s->depth % SCRATCH_LEVELS];
    s->marks[s->depth % SCRATCH_LEVELS] = arena_mark(a);
    ++s->depth;
    return a;
}

void scratch_end(Scratch* s) {
    ASSERT(s->depth > 0);
    --s->depth;
    const u32 slot = s->depth % SCRATCH_LEVELS;
    arena_reset(&s->arenas[slot], s->marks[slot]);
}

u32 scratch_depth(const Scratch* s) { return s->depth; }
