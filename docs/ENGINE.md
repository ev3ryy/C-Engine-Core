# Engine documentation

This is the single design and rules reference for the engine core.

## 1. Project and fixed decisions

A minimal, fast game engine core in pure C11. The core knows nothing about the
game or graphics. Game, renderer, audio, etc. live in plugins (DLLs/SOs with
hot reload in dev; statically linked in release).

The core consists of base types and allocators, platform layer and main loop,
plugin registry and hot reload, slot map, job system, event bus and profiler.

| Item | Decision |
|---|---|
| Language | C11 (`-std=c11`). C23 and GNU extensions outside `base/compiler.h` are forbidden |
| Compiler | clang only (`clang` or `clang-cl`). MSVC is not supported |
| Platform | Windows 10 1809+ x86-64 first. Linux and macOS later, keep ARM64 in mind |
| Linux | Headless backend only for now, for TSan and CI |
| CRT | Dynamic UCRT (`/MD`) for host and plugins |
| Architecture | Baseline `x86-64-v2`; `v3` (AVX2) only behind a build flag |
| Core dependencies | **None.** Only what the OS ships (`kernel32`, `user32`, `synchronization`; everything else via `LoadLibrary`). XInput is `LoadLibrary`-ed, never linked |
| Plugin dependencies | Single-header libraries (stb etc.) are allowed if they pull in nothing else |
| Fibers | **Not used.** Counters, continuations and non-blocking jobs |
| Build system | Custom `build.c` in the nob.h style. No CMake, make, etc. |
| Plugins | Any language with a C ABI. The plugin ABI is pure C |

If a task requires deviating from this table, stop and ask the user.

## 2. Build and checks

Bootstrap (once): `clang build.c -o build.exe`.

`build debug`, `build release`, `build asan`, `build ubsan`, `build test`,
`build bench`, `build loc`, `build tsan` (Linux only) and
`build [config] --plugins-static` are implemented by `build.c`. Binaries land
in `build/<config>/`.

`build test` runs `test_base`, `test_alloc`, `test_platform`, `test_core`,
`test_slotmap`, `test_jobs`, `test_events`, `test_window` and `test_plugin`.
`build tsan` builds and runs `test_platform`, `test_core`, `test_jobs`,
`test_events`, `test_window` and `test_plugin` under `-fsanitize=thread` on
Linux (on Windows it fails with a pointer to WSL). Every config also builds
the demo plugin DLL/SO and a v1 variant (for the migration test), plus the
failing-reload variant (for the rollback test).

TSan is not available on Windows. Multithreaded tests (jobs, events, profiler,
plugins) must be run under TSan on the Linux headless backend.

### Flags (do not weaken)

`-std=c11 -Wall -Wextra -Wpedantic -Werror -Wshadow -Wvla -Wstrict-prototypes -Wmissing-prototypes`

- Release: `-O2` (`-O3` only when benchmarks justify it), `-fno-math-errno`.
- Strict aliasing stays on. Type punning only via `memcpy` or union.
- **Forbidden:** disabling a warning, adding `-Wno-*`, `#pragma warning(disable)`, or bypassing `-Werror` to "get the build through". Fix the code. A single suppression is allowed only with an explanatory comment and after agreement.

### Unity build

- Core: one translation unit (`engine_unity.c`) that includes the modules' `.c` files. Each plugin: its own unity TU built into a DLL.
- Consequence: all internal functions are `static`, and names must not collide across modules. A module prefix is mandatory.
- Rebuild by mtime and `.d` files (`-MMD`), with command/define fingerprints so flag changes rebuild.
- Plugin PDBs carry a unique per-build name, and the registry loads a unique copy of the DLL.

## 3. Repository layout

```
build.c            build system
base/              types, macros, assert, Str/Span, hash, hashmap, array macros, RNG, compiler.h
alloc/             arena, scratch/frame, pool, TLSF heap, debug guards
platform/          win32/, linux_headless/ (all arch/OS-specific code lives only here)
core/              profiler, slotmap, events
jobs/              job system
plugin/            registry, services, hot reload
host/              main, main loop, config, log sink
plugins/           demo plugins
tests/             unit, stress, bench/
tools/             helper utilities (loc, etc.)
docs/              ENGINE.md
```

Module dependencies point strictly downward: `base` ← `alloc` ← `platform` ← `core`/`jobs` ← `plugin` ← `host`.
A lower layer never includes a header from a higher one. `base` knows nothing about the platform.

### Module line budgets

Reference figures; measure with `build loc` (it reports each module separately,
including the portable platform files and excluding the Linux headless backend,
`build.c`, tests and tools).

| Module | Budget (lines) |
|---|---:|
| base | 900 |
| alloc | 1000 |
| platform (win32 + portable platform files) | 1500 |
| core/profiler | 933 |
| core/slotmap | 300 |
| core/events | 400 |
| jobs | 1100 |
| plugin | 900 |
| host | 500 |
| **Total** | **7533** |

If a module exceeds its budget by more than ~20%, stop and tell the user why
instead of silently bloating the code. `build loc` prints over-budget status
rather than hiding it in an aggregate row.

## 4. Coding contract

### Memory

- **No `malloc`, `free`, `realloc`, `calloc` in the core.** All allocations go through an explicit `Allocator*`. Exception: the implementation of the heap backend itself, inside `platform/` (vm).
- No hidden allocations. A function that needs memory takes an allocator parameter.
- Memory does not cross module boundaries via the CRT (host and plugins may have separate CRT state). Whoever allocates in the host frees in the host.
- Alignment: shared structures on `CACHE_LINE = 64`; per-thread data padded against false sharing. Containers allocate with the element's real alignment; over-aligned types are supported through explicit alignment parameters.
- Container OOM is failure-atomic: the old buffer/content stays valid and the caller gets an error; typed containers return failure instead of corrupting state.
- The arena reserves address space and commits in 64 KB chunks. Scratch is two arenas per thread (against aliasing). The frame arena is reset after the frame barrier.
- VM regions are `VM_GRANULE` (64 KB) aligned on every backend; commit/decommit round the original `offset + len` range, not an already-rounded offset.

### Language

- No recursion, VLA, or `alloca`.
- No global mutable state. The only exception: a single `Engine` pointer in the host. Plugins do not have it.
- No `setjmp`/`longjmp` or exceptions in the core. SEH only in plugin call wrappers (dev mode).
- Errors are returned as codes. `ASSERT` works in dev only; `VERIFY` and `PANIC` always.
- No `printf`/`malloc` on hot paths. Logging goes through the log sink.
- Type punning: `memcpy` or union, not pointer reinterpret casts.
- Container operations that can allocate return failure; `push`/`reserve` never write through NULL on OOM.

### Style

- Types: `u8 u16 u32 u64`, `i8 i16 i32 i64`, `f32 f64`, `usize`. `Str` and `Span` (ptr+len, no NUL).
- Naming: types `PascalCase`; functions and variables `snake_case` with a module prefix (`arena_alloc`, `slotmap_get`, `job_submit`); macros and constants `UPPER_SNAKE`.
- UTF-8 everywhere inside the core. Conversion to UTF-16 only at the platform layer boundary.
- One header per module: the public API. Implementation in `.c`. Include guards: no `#pragma once`, classic `#ifndef` only.
- Comments explain **why**, not **what**. No decorative banners, no restating the obvious, no historical milestone notes.
- Keep functions short. If a function exceeds ~80 lines, consider splitting it.

### Concurrency

- Every atomic operation states its memory order **explicitly**. Anything weaker than `seq_cst` carries a comment justifying it (which happens-before edge it relies on).
- `volatile` is not used for synchronization.
- The Chase-Lev deque is implemented with the memory orders from Lê et al. Deviations from the published algorithm are forbidden without justification. Indices are signed; empty pop stores `bottom = -1`.
- A job **never** waits inside itself. Waiting is allowed only from external threads and must be "helping" (the thread runs other jobs). Debug builds assert this.
- Job dependencies: `JobCounter` with generation and `job_submit_after`. No blocking primitives inside jobs. A counter is freed only after `jobs_wait` (or synchronous completion of the last decrement); `count == 0` alone is not enough because continuations may still be queueing (`done` stamp).
- One `platform_wait/wake` for sleep/wake (`WaitOnAddress` on Windows). Spin, then park.
- Any new lock-free code ships with a stress test (see §8).

### TLS and ThreadCtx

- **TLS is not part of the public ABI.** Instead, an explicit `ThreadCtx*` is passed to every callback and job (scratch arenas, profiler buffer, worker id, frame arena).
- `_Thread_local` inside the core is allowed only in `platform/`, to obtain the current `ThreadCtx*` on external threads, and never in plugins.

## 5. Subsystem decisions

- **Loop:** integer-nanosecond time, fixed step with an accumulator, step limit per frame (default 5), dt clamp after a debugger pause, `alpha` for interpolation. Frame phases: `input → events flush → frame callback (fixed steps + render) → plugin update → reload barrier → optional barrier callback → pacing`. The barrier callback is where profiler collection runs. A final event flush is performed before detaching the main context on shutdown.
- **Window:** the process main thread owns the window, message pump, and Raw Input. The engine runs on its own thread and attaches its event/profiler context on the loop thread. They talk through a lock-free input queue plus a reverse command channel. The core knows nothing about the graphics API; the render plugin receives the `HWND`. Raw Input is registered `RIDEV_NOLEGACY | RIDEV_INPUTSINK`, so the flat `InputEvent` stream has a single source and the ring order is the hardware order. The command ring resets counters before publishing a new window; a shared process timer is never used for sleeping.
- **Jobs:** workers = physical cores − 1 by default (the main thread helps too), a separate small IO pool, fixed-capacity Chase-Lev deque (on overflow: run inline), MPMC injector for external threads, 2 priorities, xorshift victim selection for steals. A job occupies one cache line (`fn`, 32-byte inline payload, counter); signature `fn(ThreadCtx*, void*)`. `jobs_wait_idle` can drain both pools with or without a helping context.
- **Slot map:** handle `u64 = index:32 | generation:24 | type:8`, zero is invalid. A slot whose generation hits the maximum is retired. Dense array + swap-remove, iteration without holes (empty-safe `SLOTMAP_FOREACH`). Typed via `SLOTMAP_DEFINE(Name, T)`. Deletions are deferred to the frame boundary.
- **Events:** POD events, type id = hash of the name with a collision check at registration; names up to `EVENTS_NAME_MAX` + NUL. Writes go to a per-thread lock-free byte ring; the flusher stages payloads in the bus's own arena. Queued delivery on the main thread in per-thread post order; immediate delivery on the main thread only. `claimed` is read atomically in stats.
- **Profiler:** `PROF_ZONE(ctx, "name")`, a 16-byte record `{tsc, zone_id|flags, arg}` written to a per-thread SPSC ring without atomics. Flight recorder, Chrome Trace JSON export (Perfetto), crash dump. With `PROF_ENABLED=0` it compiles to nothing. Data is collected only at the frame barrier; nesting deeper than `PROF_STACK_DEPTH` keeps the first stored spans and counts overflow unmatched entries. Zone lookup compares names on hash collision and truncates UTF-8 on codepoint boundaries. Trace output is one exact-size allocation. Crash readers see atomically published frame/count/spans.
- **Plugins:** one export (`plugin_get_desc`), a versioned append-only `EngineAPI`, state in host memory. Every subscription, service, change hook and background job is bound to the plugin's `owner_id` and removed before unload or reload. A reload loads a unique copy of the DLL (the original stays writable for the compiler), cancels/drains owner jobs, snapshots old bindings, runs `migrate` on a version change and `on_reload` on the new state buffer, and commits atomically. A failed load, identity/dependency change, migrate or `on_reload` removes new bindings, unloads the new module, restores the pre-reload state, fault flag, module and old binding snapshot. Name and dependency set are immutable across a reload. Faults mark the plugin faulted and unbind its services/subscriptions at the next safe barrier.
- **Crash handler:** `platform/win32/crash.c` installs the Win32 unhandled-exception filter, loads `dbghelp.dll` dynamically at install time and writes `crash.dmp` plus an aux text dump via the registered hook. The filter allocates nothing and takes no engine lock, but it is best-effort: CRT/OS/dbghelp calls can take process locks and a stack-overflow crash may not have enough stack. It is the process crash-policy owner (swaps/restores the previous filter). `SetUnhandledExceptionFilter` does not suspend other threads, so shared profiler/slot state is read through the atomic snapshot protocol and may still be mid-update. ASan needs `handle_segv=0` in the crashing child so the filter sees the AV.
- **Host memory budgets:** each subsystem receives its own tagged vm allocator with a soft budget; shutdown reports live/peak and exits nonzero on leaks or over-budget peaks. The report also runs on failed startup.

## 6. Plugin and ABI rules

The ABI is pure C and is an **API contract that must not be broken silently**.

- The only plugin export: `plugin_get_desc()`. It returns `{name, version, state_size, deps[], init, update, shutdown, on_reload, migrate}`.
- The plugin receives `EngineAPI*`. The table is versioned (`api_version`, `struct_size`) and **extended only by appending at the end**. Removing, renaming, or reordering fields is forbidden. Any change to `EngineAPI` or `PluginDesc` requires explicit user approval and an `api_version` bump.
- A plugin does not link against the core; everything goes through `EngineAPI`.
- **Plugin state lives in host memory** (`state_size`), not in plugin globals.
- A plugin has no mutable globals and no pointers to plugin code or data inside host-owned state (callbacks, pointers to string literals); they dangle after unload.
- Strings from a plugin (profiler zone names, event types, services, log channels) are **interned in the host** at registration.
- Event subscriptions, services, change hooks and background jobs are bound to the plugin's `owner_id` and removed automatically on unload.
- Plugins couple to each other only through the service registry (`name+version → vtable`, accessed via a `ServiceRef` with double indirection). Service slots never move; unregister nulls the vtable.
- Resources across frames and reloads are addressed by handles (slot map), not pointers.
- Dev mode: plugin calls are wrapped in SEH (including `plugin_get_desc`). A crash marks the plugin as faulted; the host keeps running.
- Release: plugins can be linked statically through the same `PluginDesc`, without hot reload. Static builds expose refusal stubs for the load/reload entry points.

### Hot reload invariants (tests must verify them)
1. Reload happens only at the frame barrier.
2. The plugin's background jobs are cooperatively cancelled (`job_cancelled`) by `owner_id` and drained before reload; new submissions are refused while cancelling.
3. The DLL is copied under a unique name (so the PDB is not locked); failed copies and modules are removed.
4. On a load, identity, migration, or `on_reload` failure, roll back to the pre-reload state, old module, old fault flag and old bindings.
5. After N cycles there are no leaked DLL instances, files, state allocations, or dangling subscriptions/services.

## 7. Definition of done

A change is done only if:
1. `build test` is green (ASan+UBSan on Windows).
2. Multithreaded code has been run under TSan on Linux headless.
3. Benchmarks meet the reference thresholds in §9 and failures affect exit status.
4. There are no warnings under `-Werror`.
5. Line counts are within budget (`build loc`), or the overrun is reported.

Do not "optimize" without a benchmark. Do not claim a speedup without numbers.

## 8. Testing

A custom micro-harness (`tests/test.h`). No external test frameworks. Child
crash tests have timeouts and treat normal completion/42 sentinel as failure.
The test runner rejects unknown options, empty filters and registration
overflow. Mandatory plugin fixtures are failures when missing, not silent
skips.

Required coverage:
- Allocators: bounds, alignment (including over-aligned), poison, guards,
  reset/mark, OOM failure-atomicity for base containers.
- Slot map: fuzzing random operations against a reference model, ABA,
  generation overflow, empty-safe iteration.
- Jobs: stress with random dependencies really queued (not inline-only), many
  producers/consumers with unique IDs, `parallel_for` correctness, large item
  sizes, helping waits, shutdown drain, no-wait-inside-job debug death.
- Events: delivery order, unsubscribe by `owner_id`, id collisions, name/size
  bounds, active writer/drainer stress.
- Profiler: record integrity with exact counts, nesting overflow, hash
  collisions, UTF-8 truncation, JSON trace validity and exact-size allocation.
- Hot reload: automated rebuild/reload cycles, rollback on failed
  `migrate`/`on_reload` after new bindings are created, owner job cancellation,
  dependency cycles and order, static-mode stubs, no leaked files/modules.
- Platform: VM alignment/accounting edge cases, long UTF-8 paths, self-copy
  refusal, wait/wake stress and real timeouts, topology bounds, crash dump.

## 9. Performance reference thresholds

Reference points for benchmarks in `tests/bench/`; not promises. A printed
`FAIL` (>2x threshold) fails the benchmark process; `<= 0` threshold rows are
for the record.

| Operation | Threshold |
|---|---|
| Arena alloc | a few ns |
| Slot map lookup | 2-3 ns |
| Profiler zone (begin+end) | <= ~20 ns |
| Job overhead (submit+execute of an empty job) | ~100-200 ns |
| `parallel_for` | close to linear in physical cores |
| Hot reload without compilation | < ~100-200 ms |
| Release exe | hundreds of KB; initial committed memory a few MB |

Measurements vary with machine and load; record the machine when quoting.

## 10. Glossary

- **ThreadCtx**: explicit per-thread context (scratch arenas, profiler buffer, worker id, frame arena), passed to every callback.
- **Frame barrier**: the end-of-frame point where all frame jobs have finished; frame arena reset, profiler collection, and hot reload are safe there.
- **owner_id**: identifier of the plugin that owns subscriptions, services, and jobs; the key for automatic cleanup on unload.
- **ServiceRef**: a stable reference to a service via double indirection; survives a provider reload.
- **Unity build**: building a module as a single translation unit by `#include`-ing its `.c` files.
