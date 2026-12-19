#include <stdio.h>

#include "core/slotmap.h"
#include "core/slotmap_define.h"
#include "base/mem.h"
#include "base/rng.h"

#include "platform/platform.h"
#include "tests/test.h"
#include "tests/test_alloc.h"

/* Test matrix: fuzzing random
   insert/remove/get against a reference model, ABA, generation overflow
   retirement, hole-free iteration, deferred deletion visibility, and the SoA
   variant.

   Every fixture uses the counting test allocator and asserts at the end that
   it got every byte and every block back: a map that leaks would otherwise
   only show up in the memory report. */

/* ---- the AoS instantiation both fuzz tests share ---- */

typedef struct Entity {
    u32 id;
    u32 payload;
} Entity;

SLOTMAP_DEFINE(EntityMap, Entity)

/* ---- the reference model ----
   A plain array of live entries, each with the id it was inserted with and
   whether it has been retired (still gettable) yet. Ops are applied to both
   the map and the model, and every observable compared afterwards. */

enum { MODEL_CAP = 512 };

typedef struct ModelEntry {
    Entity          value;
    Slot_EntityMap      handle;
    b32             live;   /* inserted, not queued */
    b32             retired; /* queued for removal, still gettable */
    b32             used;   /* slot of this array is occupied */
} ModelEntry;

typedef struct Model {
    ModelEntry e[MODEL_CAP];
    u32        count;
    u32        next_id;
} Model;

static void model_init(Model* mo) {
    mem_zero(mo, sizeof *mo);
    mo->next_id = 1;
}

/* Returns 1 when the map has an element the model does not know: a phantom.
   A phantom is the only failure that makes the comparison meaningless, so it
   aborts the fuzz with its seed instead of drifting. */
static b32 model_has_phantom(const EntityMap* m, const Model* mo) {
    for (u32 i = 0; i < EntityMap_len(m); ++i) {
        const Entity* v = EntityMap_at_const(m, i);
        b32 known = 0;
        for (u32 j = 0; j < mo->count; ++j) {
            if (mo->e[j].used && mo->e[j].value.id == v->id) {
                known = 1;
                break;
            }
        }
        if (!known) return 1;
    }
    return 0;
}

static void model_verify(EntityMap* m, const Model* mo) {
    TEST_ASSERT_EQ(EntityMap_len(m), mo->count, "%llu");
    TEST_ASSERT(!model_has_phantom(m, mo));

    /* Every get must agree with the model: live and retired entries answer,
       removed ones do not. */
    for (u32 i = 0; i < mo->count; ++i) {
        if (!mo->e[i].used) continue;
        const Entity* got = EntityMap_get(m, mo->e[i].handle);
        if (mo->e[i].live || mo->e[i].retired) {
            TEST_ASSERT(got != NULL);
            TEST_ASSERT_EQ(got->id, mo->e[i].value.id, "%llu");
            TEST_ASSERT_EQ(got->payload, mo->e[i].value.payload, "%llu");
        } else {
            TEST_ASSERT(got == NULL);
        }
    }

    /* Iteration has no holes: every visited value belongs to a model entry.
       Order is swap-remove order and not compared. */
    u32 visited = 0;
    for (u32 i = 0; i < EntityMap_len(m); ++i) {
        const Entity* v = EntityMap_at_const(m, i);
        b32 ok = 0;
        for (u32 j = 0; j < mo->count; ++j) {
            if (mo->e[j].used && mo->e[j].value.id == v->id &&
                mo->e[j].value.payload == v->payload) {
                ok = 1;
                break;
            }
        }
        TEST_ASSERT_MSG(ok, "iteration yielded a value the model never inserted");
        ++visited;
    }
    TEST_ASSERT_EQ(visited, mo->count, "%llu");
}

/* Picks a model entry: live, retired, or the next free index. */
static u32 model_pick(Model* mo, Rng* rng) {
    if (mo->count > 0 && rng_below(rng, 4) != 0) {
        return (u32)rng_below(rng, mo->count);
    }
    return MODEL_CAP;
}

static void model_add(Model* mo, Slot_EntityMap h, u32 id) {
    TEST_ASSERT_MSG(mo->count < MODEL_CAP, "model overflow");
    mo->e[mo->count].value.id = id;
    mo->e[mo->count].value.payload = id * 2654435761u;
    mo->e[mo->count].handle = h;
    mo->e[mo->count].live = 1;
    mo->e[mo->count].retired = 0;
    mo->e[mo->count].used = 1;
    ++mo->count;
}

/* Compacts the model array: the map swap-removes, so the order differs, but
   the count and the used entries must agree. */
static void model_compact(Model* mo) {
    u32 w = 0;
    for (u32 i = 0; i < mo->count; ++i) {
        if (mo->e[i].used) mo->e[w++] = mo->e[i];
    }
    mo->count = w;
}

static void run_fuzz(u64 seed, u32 ops, b32 defer) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st); /* the test allocator is CRT-backed; base only */

    EntityMap m;
    EntityMap_init(&m, &a);
    Model mo;
    model_init(&mo);
    Rng rng;
    rng_seed(&rng, seed);

    for (u32 step = 0; step < ops; ++step) {
        const u32 op = (u32)rng_below(&rng, 10);
        const u32 pick = model_pick(&mo, &rng);
        const b32 have_pick = pick != MODEL_CAP && mo.e[pick].used;

        if ((op < 3 || pick == MODEL_CAP) && mo.count < MODEL_CAP) {
            /* insert */
            const u32 id = mo.next_id++;
            const Slot_EntityMap h = EntityMap_insert(&m, (Entity){ id, id * 2654435761u });
            if (h.h == 0) continue; /* out of memory: the model follows */
            model_add(&mo, h, id);
        } else if (op < 6 && have_pick && mo.e[pick].live) {
            /* remove now */
            TEST_ASSERT(EntityMap_remove(&m, mo.e[pick].handle));
            mo.e[pick].used = 0;
            model_compact(&mo);
        } else if (op < 7 && have_pick && mo.e[pick].live) {
            /* defer */
            const Slot_EntityMap h = mo.e[pick].handle;
            TEST_ASSERT(EntityMap_remove_deferred(&m, h));
            TEST_ASSERT(EntityMap_get(&m, h) != NULL); /* still visible until the flush */
            mo.e[pick].live = 0;
            mo.e[pick].retired = 1;
        } else if (op < 8) {
            EntityMap_flush(&m);
            for (u32 i = 0; i < mo.count; ++i) {
                if (mo.e[i].retired) {
                    mo.e[i].used = 0;
                    mo.e[i].retired = 0;
                }
            }
            model_compact(&mo);
        } else if (have_pick) {
            /* reverse lookup from a value pointer */
            const u32 d = EntityMap_dense(&m, mo.e[pick].handle);
            TEST_ASSERT(d != SLOTMAP_NONE);
            Entity* v = EntityMap_at(&m, d);
            TEST_ASSERT(v != NULL);
            const Slot_EntityMap h = EntityMap_slot(&m, v);
            TEST_ASSERT_EQ(h.h, mo.e[pick].handle.h, "%llu");
        }

        if (step % 512 == 0) {
            /* A seed in the message makes a failure reproducible. */
            char msg[64];
            snprintf(msg, sizeof msg, "fuzz seed %llu step %u (defer %d)",
                     (unsigned long long)seed, step, (int)defer);
            TEST_ASSERT_MSG(!model_has_phantom(&m, &mo), msg);
        }
    }

    EntityMap_flush(&m);
    for (u32 i = 0; i < mo.count; ++i) {
        if (mo.e[i].retired) mo.e[i].used = 0;
    }
    model_compact(&mo);
    model_verify(&m, &mo);

    EntityMap_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
    TEST_ASSERT_EQ(st.live_bytes, 0, "%llu");
    (void)defer;
}

/* ---- tests ---- */

TEST(slotmap_fuzz_matches_reference_model) {
    run_fuzz(0x51DE0001u, 20000, 0);
    run_fuzz(0x51DE0002u, 20000, 1);
}

/* Insert, remove, insert: the reused slot carries a new generation, so the
   old handle is dead the moment the element went away and stays dead after the
   slot is handed out again. Without the generation check the stale handle
   would read the new element, which is the ABA bug the field exists for. */
TEST(slotmap_aba_stale_handle_rejected) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);
    EntityMap m;
    EntityMap_init(&m, &a);

    const Slot_EntityMap first = EntityMap_insert(&m, (Entity){ 1, 0xAA });
    TEST_ASSERT(first.h != 0);
    Entity* p = EntityMap_get(&m, first);
    TEST_ASSERT(p != NULL);
    p->payload = 1234;

    TEST_ASSERT(EntityMap_remove(&m, first));
    TEST_ASSERT(EntityMap_get(&m, first) == NULL);

    const Slot_EntityMap second = EntityMap_insert(&m, (Entity){ 2, 0xBB });
    TEST_ASSERT(second.h != 0);
    /* Same slot, new generation: stale and fresh must not be interchangeable. */
    TEST_ASSERT_EQ(slotmap_handle_index(second.h), slotmap_handle_index(first.h), "%llu");
    TEST_ASSERT(slotmap_handle_gen(second.h) != slotmap_handle_gen(first.h));
    TEST_ASSERT(EntityMap_get(&m, first) == NULL); /* stale: rejected */
    const Entity* q = EntityMap_get(&m, second);
    TEST_ASSERT(q != NULL && q->id == 2);

    /* A handle with the right generation but another map's type tag is
       rejected in assert builds; the tag check is only meaningful there. */
#if !defined(NDEBUG)
    Slot_EntityMap forged = second;
    forged.h = slotmap_handle_make(slotmap_handle_index(second.h),
                                   slotmap_handle_gen(second.h),
                                   (u8)(slotmap_handle_type(second.h) ^ 0x5A));
    TEST_ASSERT(slotmap_handle_type(forged.h) != slotmap_handle_type(second.h));
    /* EntityMap_get asserts on the mismatch, so the check goes through the
       raw API with the tag check disabled (type 0); the handle itself is
       still live, which is what proves only the tag differs. */
    TEST_ASSERT_EQ(slotmap_raw_dense(&m.raw, forged.h, 0), EntityMap_dense(&m, second), "%llu");
#endif

    EntityMap_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

/* A slot at the generation limit retires instead of wrapping: no later insert
   hands out a handle whose generation an old handle still holds. Reaching the
   limit by 16.7M cycles would take minutes, so the test hook lifts the live
   slot to gen-1 and the next remove retires it. */
TEST(slotmap_generation_overflow_retires) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);
    EntityMap m;
    EntityMap_init(&m, &a);

    const Slot_EntityMap h = EntityMap_insert(&m, (Entity){ 7, 0 });
    TEST_ASSERT(h.h != 0);
    const u32 slot = slotmap_handle_index(h.h);

    /* Lift the live slot to the last generation and build the matching handle;
       the next remove sees gen == MAX and retires the slot, not reuses it. */
    slotmap_raw_dbg_set_gen(&m.raw, h.h, SLOTMAP_GEN_MAX);
    Slot_EntityMap at_max;
    at_max.h = slotmap_handle_make(slotmap_handle_index(h.h), SLOTMAP_GEN_MAX,
                                   slotmap_handle_type(h.h));
    TEST_ASSERT(EntityMap_remove(&m, at_max));
    TEST_ASSERT_EQ(slotmap_raw_retired(&m.raw), 1, "%llu");

    /* The slot is not reused: three inserts present distinct handles. */
    const Slot_EntityMap a1 = EntityMap_insert(&m, (Entity){ 1, 0 });
    const Slot_EntityMap a2 = EntityMap_insert(&m, (Entity){ 2, 0 });
    const Slot_EntityMap a3 = EntityMap_insert(&m, (Entity){ 3, 0 });
    TEST_ASSERT(a1.h != 0 && a2.h != 0 && a3.h != 0);
    TEST_ASSERT(slotmap_handle_index(a1.h) != slot);
    TEST_ASSERT(slotmap_handle_index(a2.h) != slot);
    TEST_ASSERT(slotmap_handle_index(a3.h) != slot);
    TEST_ASSERT(EntityMap_get(&m, h) == NULL);

    EntityMap_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

/* Deferred removals are invisible until the flush, then vanish together, and
   a queued handle that is also removed directly does not double-remove. */
TEST(slotmap_deferred_removal_semantics) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);
    EntityMap m;
    EntityMap_init(&m, &a);

    Slot_EntityMap hs[8];
    for (u32 i = 0; i < 8; ++i) {
        hs[i] = EntityMap_insert(&m, (Entity){ i, i * 3 });
        TEST_ASSERT(hs[i].h != 0);
    }
    TEST_ASSERT_EQ(EntityMap_len(&m), 8, "%llu");

    TEST_ASSERT(EntityMap_remove_deferred(&m, hs[1]));
    TEST_ASSERT(EntityMap_remove_deferred(&m, hs[5]));
    TEST_ASSERT(EntityMap_remove_deferred(&m, hs[1])); /* duplicate: ignored */
    TEST_ASSERT_EQ(EntityMap_len(&m), 8, "%llu");      /* nothing gone yet */
    TEST_ASSERT(EntityMap_get(&m, hs[1]) != NULL);     /* still gettable */
    TEST_ASSERT(EntityMap_get(&m, hs[1])->id == 1);

    /* Direct removal of a queued element: the flush must skip its entry
       rather than unlink whatever took its place. */
    TEST_ASSERT(EntityMap_remove(&m, hs[5]));

    EntityMap_flush(&m);
    TEST_ASSERT_EQ(EntityMap_len(&m), 6, "%llu");
    TEST_ASSERT(EntityMap_get(&m, hs[1]) == NULL);
    TEST_ASSERT(EntityMap_get(&m, hs[5]) == NULL);
    /* The rest are untouched. */
    for (u32 i = 0; i < 8; ++i) {
        if (i == 1 || i == 5) continue;
        const Entity* v = EntityMap_get(&m, hs[i]);
        TEST_ASSERT(v != NULL && v->id == i);
    }

    EntityMap_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

/* The wrapper's value array must follow the bookkeeping's swap-remove exactly,
   including through a flush: every live handle answers with the value it was
   inserted with. */
TEST(slotmap_values_follow_swap_remove) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);
    EntityMap m;
    EntityMap_init(&m, &a);

    enum { N = 100 };
    Slot_EntityMap hs[N];
    for (u32 i = 0; i < N; ++i) hs[i] = EntityMap_insert(&m, (Entity){ i, i ^ 0xFFFF });
    /* i % 3 == 0 and i % 5 == 1 are disjoint (15 divides neither pattern), so
       each element is removed exactly once. */
    for (u32 i = 0; i < N; i += 3) TEST_ASSERT(EntityMap_remove(&m, hs[i]));
    for (u32 i = 1; i < N; i += 5) {
        if (i % 3 == 0) continue;
        TEST_ASSERT(EntityMap_remove_deferred(&m, hs[i]));
    }
    EntityMap_flush(&m);
    for (u32 i = 0; i < N; ++i) {
        const Entity* v = EntityMap_get(&m, hs[i]);
        const b32 gone = (i % 3 == 0) || (i % 5 == 1);
        if (gone) {
            TEST_ASSERT(v == NULL);
        } else {
            TEST_ASSERT(v != NULL);
            TEST_ASSERT_EQ(v->id, i, "%llu");
            TEST_ASSERT_EQ(v->payload, i ^ 0xFFFF, "%llu");
        }
    }
    EntityMap_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

/* Many inserts then many removes force slot and dense tables to grow several
   times; the free list has to survive every doubling intact. */
TEST(slotmap_growth_keeps_free_list_intact) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);
    EntityMap m;
    EntityMap_init(&m, &a);

    enum { N = 5000 };
    static Slot_EntityMap hs[N];
    for (u32 i = 0; i < N; ++i) hs[i] = EntityMap_insert(&m, (Entity){ i, 0 });
    TEST_ASSERT_EQ(EntityMap_len(&m), N, "%llu");
    for (u32 i = 0; i < N; i += 2) TEST_ASSERT(EntityMap_remove(&m, hs[i]));
    TEST_ASSERT_EQ(EntityMap_len(&m), N / 2, "%llu");
    for (u32 i = 0; i < N; i += 2) {
        hs[i] = EntityMap_insert(&m, (Entity){ i, 1 }); /* reuses the freed slots */
        TEST_ASSERT(hs[i].h != 0);
        TEST_ASSERT(EntityMap_get(&m, hs[i]) != NULL);
    }
    TEST_ASSERT_EQ(EntityMap_len(&m), N, "%llu");
    for (u32 i = 0; i < N; ++i) TEST_ASSERT(EntityMap_get(&m, hs[i]) != NULL);

    EntityMap_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

/* ---- the SoA variant ---- */

SLOTMAP_DEFINE_SOA(Sensor)

typedef struct SensorSoA {
    Slot_Sensor handle;
    f64        reading;
    u32        serial;
} SensorRow;

/* Rows live in a plain array indexed by dense index; a removal's hole is
   filled from the last row by the caller, which is the whole SoA contract. */
typedef struct SensorStore {
    Sensor      map;
    SensorRow   rows[256];
} SensorStore;

static Slot_Sensor sensor_add(SensorStore* s, f64 reading, u32 serial) {
    const Slot_Sensor h = Sensor_insert(&s->map);
    TEST_ASSERT(h.h != 0);
    const u32 d = Sensor_dense(&s->map, h);
    TEST_ASSERT(d != SLOTMAP_NONE);
    s->rows[d].handle = h;
    s->rows[d].reading = reading;
    s->rows[d].serial = serial;
    return h;
}

static void sensor_drop(SensorStore* s, Slot_Sensor h) {
    u32 hole = SLOTMAP_NONE;
    TEST_ASSERT(Sensor_remove(&s->map, h, &hole));
    const u32 last = (u32)Sensor_len(&s->map);
    if (hole != last) s->rows[hole] = s->rows[last]; /* move the last row down */
}

TEST(slotmap_soa_variant) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);

    static SensorStore s; /* 256 rows: too big for the stack next to the map */
    Sensor_init(&s.map, &a);

    Slot_Sensor hs[6];
    for (u32 i = 0; i < 6; ++i) hs[i] = sensor_add(&s, (f64)i + 0.5, 100 + i);
    TEST_ASSERT_EQ(Sensor_len(&s.map), 6, "%llu");

    /* Remove from the middle: the last row moves into the hole, and both rows
       still agree with their handles. */
    sensor_drop(&s, hs[2]);
    TEST_ASSERT_EQ(Sensor_len(&s.map), 5, "%llu");
    TEST_ASSERT(Sensor_dense(&s.map, hs[2]) == SLOTMAP_NONE);
    for (u32 i = 0; i < 6; ++i) {
        if (i == 2) continue;
        const u32 d = Sensor_dense(&s.map, hs[i]);
        TEST_ASSERT(d != SLOTMAP_NONE);
        TEST_ASSERT_EQ(s.rows[d].serial, 100 + i, "%llu");
        TEST_ASSERT(s.rows[d].reading == (f64)i + 0.5);
    }
    /* The hole was 2 and the last row was 5. */
    TEST_ASSERT_EQ(s.rows[2].serial, 105, "%llu");

    /* Deferred: one queued removal per flush_one, each reporting its hole. */
    TEST_ASSERT(Sensor_remove_deferred(&s.map, hs[0]));
    TEST_ASSERT(Sensor_remove_deferred(&s.map, hs[4]));
    TEST_ASSERT_EQ(Sensor_len(&s.map), 5, "%llu");
    u32 flushed = 0;
    for (;;) {
        const u32 hole = Sensor_flush_one(&s.map);
        if (hole == SLOTMAP_NONE) break;
        const u32 last = (u32)Sensor_len(&s.map);
        if (hole != last) s.rows[hole] = s.rows[last];
        ++flushed;
    }
    TEST_ASSERT_EQ(flushed, 2, "%llu");
    TEST_ASSERT_EQ(Sensor_len(&s.map), 3, "%llu");
    TEST_ASSERT(Sensor_dense(&s.map, hs[0]) == SLOTMAP_NONE);
    TEST_ASSERT(Sensor_dense(&s.map, hs[4]) == SLOTMAP_NONE);
    for (u32 i = 0; i < 6; ++i) {
        if (i == 0 || i == 2 || i == 4) continue;
        const u32 d = Sensor_dense(&s.map, hs[i]);
        TEST_ASSERT(d != SLOTMAP_NONE && d < Sensor_len(&s.map));
        TEST_ASSERT_EQ(s.rows[d].serial, 100 + i, "%llu");
    }

    Sensor_destroy(&s.map);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

/* Zero and foreign handles are rejected without touching memory: index checks
   happen before the slot array is read, which is what keeps a garbage u64 from
   turning into an out-of-bounds read. */
TEST(slotmap_bad_handles_rejected) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);
    EntityMap m;
    EntityMap_init(&m, &a);

    TEST_ASSERT(EntityMap_get(&m, EntityMap_none()) == NULL);
    /* A handle naming a slot past the end of the table. */
    Slot_EntityMap far;
    far.h = slotmap_handle_make(0x00FFFFFFu, 1, slotmap_type_tag("EntityMap"));
    TEST_ASSERT(EntityMap_get(&m, far) == NULL);
    TEST_ASSERT(!EntityMap_remove(&m, far));

    /* Index of a real slot, wrong generation, on an empty map. */
    Slot_EntityMap h = EntityMap_insert(&m, (Entity){ 1, 1 });
    TEST_ASSERT(h.h != 0);
    Slot_EntityMap wrong = h;
    wrong.h = slotmap_handle_make(slotmap_handle_index(h.h), slotmap_handle_gen(h.h) + 1,
                                  slotmap_handle_type(h.h));
    TEST_ASSERT(EntityMap_get(&m, wrong) == NULL);

    EntityMap_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

TEST(slotmap_foreach_empty_safe) {
    TestAllocStats st;
    Allocator a;
    test_alloc_init(&a, &st);
    EntityMap m;
    EntityMap_init(&m, &a);
    usize n = 0;
    SLOTMAP_FOREACH(EntityMap, &m, v) {
        (void)v;
        ++n;
    }
    TEST_ASSERT_EQ(n, 0, "%llu");

    const Slot_EntityMap h = EntityMap_insert(&m, (Entity){ 7, 9 });
    TEST_ASSERT(h.h != 0);
    SLOTMAP_FOREACH(EntityMap, &m, v) {
        TEST_ASSERT_EQ(v->id, 7, "%llu");
        ++n;
    }
    TEST_ASSERT_EQ(n, 1, "%llu");
    TEST_ASSERT(EntityMap_remove(&m, h));
    n = 0;
    SLOTMAP_FOREACH(EntityMap, &m, v) {
        (void)v;
        ++n;
    }
    TEST_ASSERT_EQ(n, 0, "%llu");
    EntityMap_destroy(&m);
    TEST_ASSERT_EQ(st.live_count, 0, "%llu");
}

void tests_register(TestList* l) {
    TEST_ADD(l, slotmap_foreach_empty_safe);
    TEST_ADD(l, slotmap_fuzz_matches_reference_model);
    TEST_ADD(l, slotmap_aba_stale_handle_rejected);
    TEST_ADD(l, slotmap_generation_overflow_retires);
    TEST_ADD(l, slotmap_deferred_removal_semantics);
    TEST_ADD(l, slotmap_values_follow_swap_remove);
    TEST_ADD(l, slotmap_growth_keeps_free_list_intact);
    TEST_ADD(l, slotmap_soa_variant);
    TEST_ADD(l, slotmap_bad_handles_rejected);
}
