# c-engine

A minimal, fast game engine core written in pure C11. The core knows nothing
about the game or graphics: game, renderer, audio and similar subsystems live
in plugins (DLLs/SOs with hot reload in dev; statically linked in release).

## Requirements

- clang (Windows and Linux). On Windows, set `LLVM_BIN` to the LLVM `bin`
  directory if clang is not on `PATH`; the default install path is also
  probed. lld is required on Windows.
- Windows 10 1809+ x86-64 or a Linux headless environment (used for TSan/CI).
- No external core dependencies: only OS libraries (`kernel32`, `user32`,
  `synchronization`; everything else is loaded dynamically when needed).

## Build

Bootstrap the build tool once:

```
clang build.c -o build.exe        (Windows)
clang build.c -o build            (Linux)
```

Then:

```
build debug                       # -g, asserts and profiling enabled
build release                     # -O2, asserts off, static plugins by default
build asan                        # AddressSanitizer
build ubsan                       # UndefinedBehaviorSanitizer
build test                        # all test binaries under ASan+UBSan
build bench                       # benchmarks (tests/bench/)
build loc                         # per-module line count vs. budget
build tsan                        # Linux only: TSan suites
build [config] --plugins-static   # link the demo plugin into the executable
```

Binaries land in `build/<config>/`. `build test` expects the demo plugin
fixtures it builds itself; missing fixtures are failures, not skips.

TSan is not available on Windows. Multithreaded suites must be run with
`build tsan` on the Linux headless backend. On clang 23/Windows the standalone
UBSan runtime links the ASan runtime archive to satisfy missing symbols; that
is a compiler-rt packaging issue, not a flag change.

## Run

```
build\debug\engine.exe --frames=120            # headless demo
build\debug\engine.exe --frames=90 --window    # windowed demo
build\release\engine.exe --frames=60           # static plugin release host
```

`--frames=N` limits frames (0 runs until quit); other options are listed by
the config parser in `host/config.c`.

## Documentation

See [`docs/ENGINE.md`](docs/ENGINE.md) for architecture, coding contract,
plugin ABI, subsystem rules, line budgets, tests and benchmarks.

## License

MIT; see `LICENSE`.
