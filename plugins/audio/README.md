# audio (Rust)

Small software audio mixer: 8 fixed voices, triangle-wave synthesis and a
per-update PCM block mix without heap allocations.

- **Plugin name:** `audio`
- **Service:** `audio.mixer` v1 with a stateless vtable over caller-owned
  voices:
  - `trigger(voice, freq_hz, duration_s, volume) -> b32`
  - `mix(voices, count, out, frames) -> f32` (returns peak level)
  - `active_voices(voices, count) -> u32`
- **Events:** `audio.play` (subscribed): `{ f32 freq_hz, duration_s, volume; }`
  triggers a tone. If all voices are busy the oldest slot is reused.

The example shows the Rust side of the plugin contract: `EngineAPI` and
`PluginDesc` are mirrored with `#[repr(C)]`, host state is plain C-layout bytes
in the host buffer, the vtable and desc are immutable statics, `init` and
`on_reload` share `bind()`, and logging formats into a fixed stack buffer with
`core::fmt` instead of allocating.

## Build

From the repository root:

```sh
cargo build --release --manifest-path plugins/audio/Cargo.toml
mkdir -p build/debug/plugins
cp plugins/audio/target/release/audio.dll build/debug/plugins/audio.dll   # Windows
# cp plugins/audio/target/release/libaudio.so build/debug/plugins/audio.so  # Linux
```

The crate has no dependencies; `panic = "abort"` keeps unwinding out of the C
ABI. Load the resulting DLL/SO through the plugin registry (`plugin_load`),
like the C `demo` plugin.
