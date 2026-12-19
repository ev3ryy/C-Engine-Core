#include "plugin/plugin.h"

#include <string.h>

#include "base/assert.h"
#include "base/hash.h"
#include "base/mem.h"

/* The service registry: name + version -> vtable, with a stable
   double-indirection reference.

   Fixed capacity and never moved, so a ServiceRef's slot pointer stays valid
   for the registry's whole life. A reference taken before the provider
   registers resolves once it does; a reference taken before a reload resolves
   to the new vtable after it, because the provider swaps the slot's contents
   rather than the slot itself.

   Registration is owner-bound: the same owner registering the same name and
   version again replaces the vtable (that is a reload), and the owner's
   unregister clears every slot it owns. Two different live owners claiming one
   name+version is refused - a silent last-writer-wins would make which plugin
   answered a call depend on load order. */

typedef struct ServiceSlot {
    u64            hash;    /* hash of name; meaningful where occupied */
    char           name[PLUGIN_NAME_MAX];
    u32            version;
    void*          vtable;  /* NULL until a provider registers */
    OwnerId        owner;   /* EVENTS_OWNER_NONE when unregistered */
    ServiceChangeFn change;
    void*          change_user;
    OwnerId        change_owner;
    b32            occupied;
} ServiceSlot;

struct Services {
    Allocator*  alloc;
    ServiceSlot* slots;
    u32         cap;
    u32         count; /* occupied slots, provider or not */
};

static u64 svc_hash(const char* name, u32 version) {
    /* Version is part of the identity, so 1.0 and 2.0 of one name are two
       services, not a replacement. */
    u64 h = hash_bytes(name, strlen(name));
    return hash_u64(h ^ ((u64)version * 0x9e3779b97f4a7c15ull));
}

Services* services_create(Allocator* a, u32 max) {
    ASSERT(a != NULL);
    if (max == 0) return NULL;
    Services* s = (Services*)mem_alloc(a, sizeof *s, 16);
    if (s == NULL) return NULL;
    mem_zero(s, sizeof *s);
    s->slots = (ServiceSlot*)mem_alloc(a, (usize)max * sizeof(ServiceSlot), 16);
    if (s->slots == NULL) {
        mem_free(a, s, sizeof *s, 16);
        return NULL;
    }
    mem_zero(s->slots, (usize)max * sizeof(ServiceSlot));
    s->alloc = a;
    s->cap = max;
    return s;
}

void services_destroy(Services* s) {
    if (s == NULL) return;
    Allocator* a = s->alloc;
    mem_free(a, s->slots, (usize)s->cap * sizeof(ServiceSlot), 16);
    mem_free(a, s, sizeof *s, 16);
}

/* Linear probe for the slot; returns the occupied slot or the first free one.
   *found says which. The table is small (PLUGIN_MAX_SERVICES) and lookups are
   not on a hot path, so a plain scan is the right amount of machinery. */
static ServiceSlot* svc_find(Services* s, const char* name, u32 version, b32* found) {
    const u64 h = svc_hash(name, version);
    for (u32 i = 0; i < s->cap; ++i) {
        ServiceSlot* slot = &s->slots[i];
        if (!slot->occupied) {
            *found = 0;
            return slot;
        }
        if (slot->hash == h && slot->version == version && strcmp(slot->name, name) == 0) {
            *found = 1;
            return slot;
        }
    }
    *found = 0;
    return NULL;
}

static void svc_notify(const ServiceSlot* slot) {
    if (slot->change != NULL) slot->change(slot->change_user, slot->name, slot->version,
                                           slot->vtable);
}

b32 services_register(Services* s, const char* name, u32 version, void* vtable, OwnerId owner) {
    ASSERT(s != NULL && name != NULL);
    ASSERT(owner != EVENTS_OWNER_NONE);
    const usize len = strlen(name);
    if (len == 0 || len >= PLUGIN_NAME_MAX) return 0;

    b32 found = 0;
    ServiceSlot* slot = svc_find(s, name, version, &found);
    if (slot == NULL) return 0; /* full */
    if (found) {
        /* A live provider that is not this owner: refuse rather than let load
           order decide who answers. */
        if (slot->owner != EVENTS_OWNER_NONE && slot->owner != owner) return 0;
        slot->vtable = vtable;
        slot->owner = owner;
        svc_notify(slot);
        return 1;
    }
    mem_zero(slot, sizeof *slot);
    mem_copy(slot->name, name, len);
    slot->name[len] = '\0';
    slot->hash = svc_hash(name, version);
    slot->version = version;
    slot->vtable = vtable;
    slot->owner = owner;
    slot->occupied = 1;
    ++s->count;
    svc_notify(slot);
    return 1;
}

void services_unregister_owner(Services* s, OwnerId owner) {
    if (s == NULL || owner == EVENTS_OWNER_NONE) return;
    for (u32 i = 0; i < s->cap; ++i) {
        ServiceSlot* slot = &s->slots[i];
        if (!slot->occupied) continue;
        /* A change hook is a binding of the owner that registered it
           (services_on_change), independent of who provides the vtable: a
           consumer's hook must go when the consumer unloads, or it fires into
           freed code. */
        if (slot->change_owner == owner) {
            slot->change = NULL;
            slot->change_user = NULL;
            slot->change_owner = EVENTS_OWNER_NONE;
        }
        if (slot->owner != owner) continue;
        /* The slot stays occupied: a ServiceRef may point at it, and the
           reference must resolve to NULL rather than to freed memory. */
        slot->vtable = NULL;
        slot->owner = EVENTS_OWNER_NONE;
        svc_notify(slot);
    }
}

void* services_lookup(Services* s, const char* name, u32 version) {
    if (s == NULL || name == NULL) return NULL;
    b32 found = 0;
    const ServiceSlot* slot = svc_find(s, name, version, &found);
    if (slot == NULL || !found) return NULL;
    return slot->vtable;
}

b32 services_ref(Services* s, const char* name, u32 version, ServiceRef* out) {
    ASSERT(s != NULL && name != NULL && out != NULL);
    const usize len = strlen(name);
    if (len == 0 || len >= PLUGIN_NAME_MAX) return 0;

    b32 found = 0;
    ServiceSlot* slot = svc_find(s, name, version, &found);
    if (slot == NULL) return 0;
    if (!found) {
        mem_zero(slot, sizeof *slot);
        mem_copy(slot->name, name, len);
        slot->name[len] = '\0';
        slot->hash = svc_hash(name, version);
        slot->version = version;
        slot->owner = EVENTS_OWNER_NONE;
        slot->occupied = 1;
        ++s->count;
    }
    out->slot = &slot->vtable;
    return 1;
}

b32 services_on_change(Services* s, const char* name, u32 version, ServiceChangeFn fn,
                       void* user, OwnerId owner) {
    ASSERT(s != NULL && name != NULL && fn != NULL);
    /* Owner zero can never be cleaned up by services_unregister_owner. */
    if (owner == EVENTS_OWNER_NONE) return 0;
    b32 found = 0;
    ServiceSlot* slot = svc_find(s, name, version, &found);
    if (slot == NULL) return 0;
    if (!found) {
        const usize len = strlen(name);
        if (len == 0 || len >= PLUGIN_NAME_MAX) return 0;
        mem_zero(slot, sizeof *slot);
        mem_copy(slot->name, name, len);
        slot->name[len] = '\0';
        slot->hash = svc_hash(name, version);
        slot->version = version;
        slot->owner = EVENTS_OWNER_NONE;
        slot->occupied = 1;
        ++s->count;
    }
    slot->change = fn;
    slot->change_user = user;
    slot->change_owner = owner;
    return 1;
}

u32 services_count(const Services* s) {
    if (s == NULL) return 0;
    u32 n = 0;
    for (u32 i = 0; i < s->cap; ++i) {
        if (s->slots[i].occupied && s->slots[i].vtable != NULL) ++n;
    }
    return n;
}

b32 services_snapshot_owner(const Services* s, OwnerId owner, ServiceBindingSnapshot* out,
                            u32 cap, u32* out_count) {
    ASSERT(out != NULL && out_count != NULL);
    u32 n = 0;
    for (u32 i = 0; i < s->cap; ++i) {
        const ServiceSlot* slot = &s->slots[i];
        if (!slot->occupied) continue;
        const b32 provides = slot->owner == owner;
        const b32 hooks = slot->change_owner == owner;
        if (!provides && !hooks) continue;
        if (n >= cap) return 0;
        mem_zero(&out[n], sizeof out[n]);
        const usize len = strlen(slot->name);
        if (len >= PLUGIN_NAME_MAX) return 0;
        mem_copy(out[n].name, slot->name, len + 1);
        out[n].version = slot->version;
        out[n].has_vtable = provides;
        out[n].vtable = provides ? slot->vtable : NULL;
        out[n].has_change = hooks;
        out[n].change = hooks ? slot->change : NULL;
        out[n].change_user = hooks ? slot->change_user : NULL;
        ++n;
    }
    *out_count = n;
    return 1;
}
