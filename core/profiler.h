#ifndef CORE_PROFILER_H
#define CORE_PROFILER_H

#include "base/allocator.h"
#include "base/compiler.h"
#include "base/types.h"
#include "platform/thread.h"

/* Profiler (ARCHITECTURE section 2, ROADMAP M3).

   Zero cost when disabled: with PROF_ENABLED=0 PROF_ZONE expands to nothing
   and no record is ever written.

   A record is {ticks, zone | kind, arg} and is 16 bytes as ARCHITECTURE
   section 2 specifies, so `arg` is a u32. Each thread appends to its own
   single-producer ring without locks; the host drains every ring only at the
   frame barrier, into the flight recorder, which is what the trace export and
   the M9 crash dump read.

   A zone is an interned id, not a string pointer: the callsite holds the id
   prof_zone_id returned, so the recording path hashes nothing and a plugin
   literal cannot go stale after a reload (CLAUDE.md section 6). The copy the
   profiler keeps is host memory and outlives the DLL.

   Collection is frame-granular, so a zone must not cross the frame barrier: a
   PROF_ZONE opened before prof_frame_mark and closed after it is closed at
   the barrier and counted as unmatched. */

#ifndef PROF_ENABLED
#define PROF_ENABLED 0 /* build.c defines it per config; off when undefined */
#endif

typedef u16 ProfZoneId;
#define PROF_ZONE_NONE ((ProfZoneId)0)
#define PROF_ZONE_MAX 0xFFFEu
#define PROF_NAME_MAX 32 /* longer interned names are truncated */
#define PROF_STACK_DEPTH 64 /* nesting depth a thread's spans are tracked to */

typedef struct ProfConfig {
    u32 ring_cap;        /* records per thread ring; power of two */
    u32 flight_frames;   /* frames the flight recorder keeps */
    u32 spans_per_frame; /* spans one frame stores; the rest are counted, not stored */
    u32 max_threads;     /* attachable rings */
    u32 max_zones;       /* interned zone names, at most PROF_ZONE_MAX */
} ProfConfig;

/* 2048 records, 128 frames, 4096 spans per frame, 64 threads, 1024 zones. */
ProfConfig prof_config_default(void);

typedef struct Profiler Profiler;

/* One profiler per process. `a` must outlive it and be used from the host
   side only while collecting or interning; rings are per thread. */
Profiler* prof_init(Allocator* a, const ProfConfig* cfg);
void      prof_shutdown(Profiler* p); /* every ring detached and drained */

/* Installs p into ctx->prof (ROADMAP 1.6): records then leave that thread's
   ring as they are made. False when max_threads is reached. Detach releases
   the ring and must happen before the context and its thread go away. */
b32  prof_attach(Profiler* p, ThreadCtx* ctx);
void prof_detach(Profiler* p, ThreadCtx* ctx);

/* Interns a host-owned copy of the name: the same name always maps to the
   same id, a new one to a never-reused id. NONE on overflow or NULL. Called
   from the host, never from a job (the table is not thread-safe). */
ProfZoneId  prof_zone_id(Profiler* p, const char* name);
const char* prof_zone_name(const Profiler* p, ProfZoneId id); /* "" for NONE */

#if PROF_ENABLED

/* Explicit spans. A thread whose ctx has no profiler records nothing. */
void prof_begin(ThreadCtx* ctx, ProfZoneId id, u32 arg);
void prof_end(ThreadCtx* ctx);

/* Scope-exit form: PROF_ZONE(ctx, id) closes at the end of the block. The
   variable name comes from __LINE__, so two zones must not start on one line;
   a begin that a longjmp skips simply never ends and is closed at the next
   barrier. */
typedef struct ProfScope {
    ThreadCtx* ctx;
    b32        recorded;
} ProfScope;

ProfScope prof_scope_open(ThreadCtx* ctx, ProfZoneId id);
void      prof_scope_close(ProfScope* s);

#define PROF_ZONE(ctx, zone_id)                                                  \
    ProfScope CONCAT(prof_scope_, __LINE__) COMPILER_CLEANUP(prof_scope_close) = \
        prof_scope_open((ctx), (zone_id))

#else /* disabled: the macros and calls vanish */

static inline void prof_begin(ThreadCtx* ctx, ProfZoneId id, u32 arg) {
    (void)ctx;
    (void)id;
    (void)arg;
}
static inline void prof_end(ThreadCtx* ctx) { (void)ctx; }
#define PROF_ZONE(ctx, zone_id) ((void)0)

#endif

/* ---- collector, host side ----
   One frame, at the barrier after every thread has been joined: first
   prof_frame_mark on each thread's ctx, so the thread's frame work has a
   visible end, then prof_collect(p, frame). The mark is written by the owner
   of the ring (or by the host once that thread is joined), and the collector
   closes whatever a ring left open at the ring's newest mark or record.
   Frames must be collected in increasing order and nonzero; a recorder slot
   is recycled every cfg.flight_frames frames. */
void prof_collect(Profiler* p, u32 frame);
void prof_frame_mark(ThreadCtx* ctx);

typedef struct ProfStats {
    u64 records;     /* records collected so far */
    u64 dropped;     /* records a full ring dropped */
    u64 unmatched;   /* ends with no begin, and spans a frame could not store */
    u32 zones;
    u32 threads;     /* rings attached right now */
    u32 frames_kept; /* recorder slots holding a frame */
} ProfStats;

void prof_stats(const Profiler* p, ProfStats* out);

/* Chrome Trace JSON (Perfetto) of the recorder: one track per thread, frame
   brackets on a frame track. out is one exact-size allocation from `a`. */
b32  prof_trace_write(Profiler* p, Allocator* a, Str* out);
void prof_trace_free(Allocator* a, Str out);

/* The recorder as text: allocation-free and lock-free, so M9 can call it from
   an unhandled-exception filter. */
b32 prof_crash_dump(Profiler* p, Str path);

#endif
