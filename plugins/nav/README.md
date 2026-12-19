# nav (Zig)

Small tile-grid navigation example: BFS shortest paths with a demo agent that
recomputes a route around a wall with two gaps.

- **Plugin name:** `nav`
- **Service:** `nav.path` v1:
  - `find_path(grid, w, h, sx, sy, gx, gy, out, cap) -> u32`
    Grid cells are bytes (`0` walkable, non-zero blocked); `out` receives
    packed cells `x | (y << 16)` from start to goal inclusive. Returns the
    number of cells written, or `0` if unreachable or `cap` is too small.
- **Events:** `nav.goal` (subscribed): `{ u32 x, y; }` retargets the demo agent.

The example shows the Zig side of the plugin contract: `EngineAPI`,
`PluginDesc` and the service vtable are plain `extern struct`s matching
`plugin/plugin.h`; the plugin needs no runtime, allocator or libc; state is a
C-layout struct in the host state buffer; the vtable and desc are immutable;
and `init`/`on_reload` share `bind()`. The single export is
`plugin_get_desc`.

## Build

From the repository root (adjust the Zig executable path):

```powershell
New-Item -ItemType Directory -Force build\debug\plugins
zig build-lib plugins/nav/nav.zig -dynamic -O ReleaseSmall `
  -target x86_64-windows -femit-bin=build/debug/plugins/nav.dll
```

Linux:

```sh
mkdir -p build/debug/plugins
zig build-lib plugins/nav/nav.zig -dynamic -O ReleaseSmall \
  -target x86_64-linux -femit-bin=build/debug/plugins/nav.so
```

Load the resulting DLL/SO through the plugin registry (`plugin_load`), like the
C `demo` plugin.
