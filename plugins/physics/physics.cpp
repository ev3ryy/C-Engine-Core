// C++ example plugin: a small 2D physics world.
//
// Game-engine task: fixed-capacity rigid-body integration with gravity and
// floor collisions. The example shows how a C++ plugin obeys the C ABI:
//   - all persistent state lives in the host-owned PhysicsState buffer;
//   - the service vtable and PluginDesc are immutable static data;
//   - init and on_reload share one bind() so a hot reload restores services
//     and event subscriptions without touching plugin globals;
//   - events are used for external impulses (in) and world impacts (out).
// The plugin is built as a DLL/SO and linked against nothing from the core:
// every host call goes through EngineAPI. See README.md for the build command.

#include "plugin/plugin.h"

#include <cstdio>

namespace phys {

constexpr u32 kMaxBodies = 16;
constexpr u32 kLogEvery = 600;

constexpr f32 kGravity = -18.0f;
constexpr f32 kFloorY = 0.0f;
constexpr f32 kRestitution = 0.55f;

constexpr const char* kServiceName = "physics.solver";
constexpr u32 kServiceVersion = 1u;
constexpr const char* kImpulseEvent = "physics.impulse";
constexpr const char* kImpactEvent = "physics.impact";

// Plain C-layout types: a consumer of physics.solver sees the same layouts.
struct Body {
    f32 x;
    f32 y;
    f32 vx;
    f32 vy;
};

struct Impulse {
    u32 index;
    f32 dx;
    f32 dy;
};

struct Impact {
    u32 index;
    f32 x;
    f32 y;
    f32 speed;
};

// The published vtable is stateless: every operation works on bodies supplied
// by the caller. The plugin's own update calls the same functions on its state.
struct SolverVt {
    void (*integrate)(Body* bodies, u32 count, f32 dt, f32 gravity);
    u32 (*resolve_floor)(Body* bodies, u32 count, f32 floor_y, f32 restitution);
};

void integrate_impl(Body* bodies, u32 count, f32 dt, f32 gravity) {
    if (bodies == nullptr || dt <= 0.0f) return;
    for (u32 i = 0; i < count; ++i) {
        Body& b = bodies[i];
        b.vy += gravity * dt;
        b.x += b.vx * dt;
        b.y += b.vy * dt;
    }
}

// Returns a bitmask of the bodies (up to kMaxBodies) that bounced this step.
u32 resolve_floor_impl(Body* bodies, u32 count, f32 floor_y, f32 restitution) {
    if (bodies == nullptr) return 0;
    u32 hits = 0;
    for (u32 i = 0; i < count && i < 32u; ++i) {
        Body& b = bodies[i];
        if (b.y < floor_y && b.vy < 0.0f) {
            b.y = floor_y;
            b.vy = -b.vy * restitution;
            hits |= 1u << i;
        }
    }
    return hits;
}

const SolverVt kSolverVt = { integrate_impl, resolve_floor_impl };

struct State {
    EngineAPI* api;
    EventType* impulse_type;
    EventType* impact_type;
    u64 steps;
    u32 impacts;
    u32 pad;
    Body bodies[kMaxBodies];
};

void on_impulse(ThreadCtx* ctx, const EventType* type, const void* payload, void* user) {
    (void)ctx;
    (void)type;
    State* s = static_cast<State*>(user);
    const Impulse* imp = static_cast<const Impulse*>(payload);
    if (s == nullptr || imp == nullptr || imp->index >= kMaxBodies) return;
    s->bodies[imp->index].vx += imp->dx;
    s->bodies[imp->index].vy += imp->dy;
}

// Re-creates every host binding. Called from init and on_reload; a host
// without an event bus still gets the service and skips the subscription.
b32 bind(EngineAPI* api, State* s) {
    if (!api->service_register(api, kServiceName, kServiceVersion,
                               const_cast<SolverVt*>(&kSolverVt))) {
        api->log(api, PLUGIN_LOG_WARN, "physics", "could not register physics.solver");
    }
    s->impulse_type = api->event_register(api, kImpulseEvent, sizeof(Impulse));
    s->impact_type = api->event_register(api, kImpactEvent, sizeof(Impact));
    if (s->impulse_type == nullptr) return 1; // no event bus attached
    return api->event_subscribe(api, s->impulse_type, on_impulse, s);
}

b32 init(EngineAPI* api, void* state) {
    State* s = static_cast<State*>(state);
    *s = State{};
    s->api = api;
    for (u32 i = 0; i < kMaxBodies; ++i) {
        Body& b = s->bodies[i];
        b.x = 1.0f + static_cast<f32>(i % 4u) * 1.5f;
        b.y = 2.0f + static_cast<f32>(i / 4u) * 1.25f;
        b.vx = (i & 1u) != 0 ? 1.25f : -0.75f;
        b.vy = static_cast<f32>(i) * 0.1f;
    }
    api->log(api, PLUGIN_LOG_INFO, "physics", "init");
    return bind(api, s);
}

b32 update(ThreadCtx* ctx, void* state, f32 dt) {
    State* s = static_cast<State*>(state);
    if (dt > 0.05f) dt = 0.05f; // a paused frame must not explode the solver
    if (dt > 0.0f) {
        kSolverVt.integrate(s->bodies, kMaxBodies, dt, kGravity);
        const u32 hits = kSolverVt.resolve_floor(s->bodies, kMaxBodies, kFloorY, kRestitution);
        if (hits != 0 && s->impact_type != nullptr) {
            for (u32 i = 0; i < kMaxBodies; ++i) {
                if ((hits & (1u << i)) == 0) continue;
                ++s->impacts;
                const Body& b = s->bodies[i];
                Impact ev = { i, b.x, b.y, b.vy < 0.0f ? -b.vy : b.vy };
                s->api->event_post(s->api, ctx, s->impact_type, &ev);
            }
        }
    }
    ++s->steps;
    if (s->steps % kLogEvery == 0 && s->api != nullptr) {
        char msg[96];
        std::snprintf(msg, sizeof msg, "%llu steps, %u impacts",
                      static_cast<unsigned long long>(s->steps), s->impacts);
        s->api->log(s->api, PLUGIN_LOG_INFO, "physics", msg);
    }
    return 1;
}

void shutdown(void* state) {
    (void)state; // no plugin-owned resources: host memory is freed by the registry
}

b32 on_reload(EngineAPI* api, void* old_state, void* new_state) {
    (void)old_state; // same-size state was already copied into new_state by the host
    State* ns = static_cast<State*>(new_state);
    ns->api = api;
    api->log(api, PLUGIN_LOG_INFO, "physics", "reloaded");
    return bind(api, ns);
}

static_assert(sizeof(Body) == 16, "physics body layout is part of the service ABI");
static_assert(sizeof(Impulse) == 12, "impulse event layout is part of the event ABI");
static_assert(sizeof(Impact) == 16, "impact event layout is part of the event ABI");

const PluginDesc kDesc = {
    PLUGIN_API_VERSION,
    sizeof(PluginDesc),
    "physics",
    1u,
    sizeof(State),
    { nullptr },
    init,
    update,
    shutdown,
    on_reload,
    nullptr,
};

} // namespace phys

// The one exported symbol; C linkage keeps the name unmangled.
extern "C" PLUGIN_EXPORT PluginDesc* plugin_get_desc(void) {
    return const_cast<PluginDesc*>(&phys::kDesc);
}
