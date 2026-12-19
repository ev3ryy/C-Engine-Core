# physics (C++)

Small 2D physics example: 16 bodies under gravity with floor collisions.

- **Plugin name:** `physics`
- **Service:** `physics.solver` v1 with a stateless vtable:
  - `integrate(bodies, count, dt, gravity)`
  - `resolve_floor(bodies, count, floor_y, restitution)` returning a bitmask
    of bodies that bounced this step
- **Events:**
  - `physics.impulse` (subscribed): `{ u32 index; f32 dx, dy; }` adds an impulse
    to a body
  - `physics.impact` (posted from update): `{ u32 index; f32 x, y, speed; }`
    when a body bounces off the floor

The example shows the C++ side of the plugin contract: state lives only in the
host-owned `State` buffer, the vtable and `PluginDesc` are immutable statics,
`init` and `on_reload` share `bind()`, and the only export is
`extern "C" plugin_get_desc()`.

## Build

From the repository root, Windows (clang++ with lld):

```powershell
New-Item -ItemType Directory -Force build\debug\plugins
& "C:\Program Files\LLVM\bin\clang++.exe" -std=c++20 -O2 -Wall -Wextra -Werror `
  -I. -fno-exceptions -fno-rtti -shared -fuse-ld=lld `
  "-Wl,/nodefaultlib:libcmt" "-Wl,/defaultlib:msvcrt" `
  "-Wl,/defaultlib:synchronization" "-Wl,/defaultlib:user32" `
  plugins/physics/physics.cpp -o build/debug/plugins/physics.dll
```

Linux:

```sh
mkdir -p build/debug/plugins
clang++ -std=c++20 -O2 -Wall -Wextra -Werror -I. -fno-exceptions -fno-rtti \
  -shared -fPIC plugins/physics/physics.cpp -o build/debug/plugins/physics.so
```

Load the resulting DLL/SO through the plugin registry (`plugin_load`), like the
C `demo` plugin.
