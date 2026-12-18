#ifndef CORE_EVENTS_H
#define CORE_EVENTS_H

#include "base/allocator.h"
#include "base/compiler.h"
#include "base/types.h"
#include "platform/thread.h"

/* Event bus (ARCHITECTURE section 2, ROADMAP M6).

   The bus is an explicit object, not a process singleton: every call takes the
   Events* it works on. CLAUDE.md section 5 forbids global mutable state, and
   the slot map and the job system settled the same tension the same way.

   A type is interned host memory: id = hash of the name, with the name copied,
   so a plugin literal cannot go stale after a reload (CLAUDE.md section 6).
   Registration refuses a second name with the same id, a name longer than
   EVENTS_NAME_MAX, and a payload no ring can hold; those are the limits, and
   everything else about calling this API is the host's contract.

   Posting is lock-free. Each attached context owns one fixed-capacity ring in
   the bus; the writer publishes a record with a release store and the frame
   thread drains with an acquire load, exactly as the profiler's rings do. A
   full ring drops the event and counts it (the profiler's policy) instead of
   blocking a worker or growing without a bound.

   Payload bytes are copied into the ring, not into the frame arena: the frame
   arena is reset at the end of the frame that posted, before the next frame's
   flush, so a payload there would be dead by delivery, and worker contexts
   have no arena reset point at all. Records and payloads are 8-byte aligned;
   an event type that needs more alignment than that is not supported.

   Ordering, exactly as ARCHITECTURE section 2 promises: the frame thread's own
   events are delivered in post order, and every other thread's events are
   delivered in that thread's post order. Nothing is promised across threads.
   Events posted while a flush runs are delivered by the next flush.

   Threads: event_register, event_subscribe, event_unsubscribe_owner,
   event_post_immediate, event_flush and event_stats belong to the frame
   thread. event_post is callable from any attached context. A handler runs on
   the frame thread, during a flush or an immediate post; it may post and may
   unsubscribe (its own owner included), but not subscribe: a subscription that
   appeared mid-delivery would receive an event it never saw begin. Payload
   memory handed to a handler is valid only for the duration of the call. */

typedef struct Events Events;
typedef struct EventType EventType;

/* Owner of subscriptions (a plugin, once M8 exists). Zero is never an owner. */
typedef u64 OwnerId;
#define EVENTS_OWNER_NONE ((OwnerId)0)

#define EVENTS_NAME_MAX 64  /* longer names are refused, not truncated */
#define EVENTS_MAX_SUBS 8   /* per type; event_subscribe returns false past it */
#define EVENTS_MAX_TYPES 4096

/* ctx is the frame context for queued delivery; payload is type->size bytes
   and is NULL only for a zero-size type. */
typedef void (*EventFn)(ThreadCtx* ctx, const EventType* type, const void* payload, void* user);

typedef struct EventSub {
    EventFn fn;
    void*   user;
    OwnerId owner;
    b32     active; /* 0 after an unsubscribe; the slot is reusable */
} EventSub;

struct EventType {
    u64         id;   /* hash of the name */
    usize       size; /* payload bytes copied per post */
    Str         name; /* points into name_buf; host memory, never the caller's */
    char        name_buf[EVENTS_NAME_MAX];
    Events*     bus;  /* the bus that owns this type */
    u32         type_slot; /* index in the bus, what a record stores */
    u32         sub_count; /* subscription slots ever used */
    EventSub    subs[EVENTS_MAX_SUBS];
};

typedef struct EventsConfig {
    u32   ring_cap;    /* bytes per context ring; power of two, at least 64 */
    u32   max_types;
    u32   max_threads; /* attachable contexts */
    usize stage_reserve; /* address space for one flush's delivered payloads */
} EventsConfig;

/* 16 KB rings, 128 types, 64 contexts, 1 MB of staging. */
EventsConfig events_config_default(void);

/* `a` backs the bus, its rings and the type table, and must outlive it. The
   frame context is not attached here: see events_attach_main. */
Events* events_init(Allocator* a, const EventsConfig* cfg);

/* Asserts every ring is empty and every context detached; flush first. */
void events_shutdown(Events* ev);

/* Installs the frame context and records the calling thread as the frame
   thread, so it must be called on that thread. False when one is attached. */
b32 events_attach_main(Events* ev, ThreadCtx* ctx);

/* Attaches a worker (or other) context; false when ctx->ev is already set or
   the bus has no free ring. Call it before the context's thread starts
   posting, or from that thread itself. */
b32 events_attach(Events* ev, ThreadCtx* ctx);

/* Releases the ring. A worker may leave records behind; the next flush still
   delivers them. The frame context may only detach once its ring is empty. */
void events_detach(Events* ev, ThreadCtx* ctx);

/* Interns the name. The same name returns the same type; a second name whose
   hash equals a registered id, a name past EVENTS_NAME_MAX, a type bigger than
   every ring, and a full table all return NULL. */
EventType* event_register(Events* ev, const char* name, usize size);

/* Test hook: as event_register, with an explicit id, so the collision refusal
   is reachable without a 64-bit hash collision. Nothing in the core calls it. */
EventType* event_register_dbg(Events* ev, const char* name, usize size, u64 id);

/* False when the type holds EVENTS_MAX_SUBS live subscriptions. */
b32 event_subscribe(Events* ev, EventType* t, EventFn fn, void* user, OwnerId owner);

/* Removes every subscription the owner holds, on every type (the M8 unload
   hook). Safe from a handler. */
void event_unsubscribe_owner(Events* ev, OwnerId owner);

/* Queues a copy of the payload into the calling context's ring. Dropped and
   counted when the ring cannot hold it; posting from a context no bus is
   attached to is a host bug and asserts. */
void event_post(ThreadCtx* ctx, EventType* t, const void* payload);

/* Delivers now, frame thread only (asserted). Never queued, never dropped. */
void event_post_immediate(Events* ev, ThreadCtx* ctx, EventType* t, const void* payload);

/* Delivers every queued event, ring by ring in attach order and in post order
   within a ring. Called once per frame in the events-flush phase, by the
   frame thread (asserted). Not reentrant. */
void event_flush(Events* ev);

typedef struct EventStats {
    u64 posted;    /* accepted posts: queued into a ring, or immediate */
    u64 delivered; /* records handed to ev_deliver, immediate included */
    u64 dropped;   /* queued posts that never reached a handler */
    u32 types;
    u32 subs; /* live subscriptions */
    u32 rings;
} EventStats;

/* After a flush that saw no new posts and no handler failure: posted ==
   delivered + dropped. A post refused by a full ring counts only in dropped,
   never in posted. */
void event_stats(const Events* ev, EventStats* out);

#endif
