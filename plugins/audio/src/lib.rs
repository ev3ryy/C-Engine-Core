// Rust example plugin: a tiny software audio mixer.
//
// Game-engine task: keep a fixed pool of voices, trigger tones from an event,
// and mix PCM frames each update without allocating. The example shows how a
// Rust cdylib speaks the C plugin ABI:
//   - EngineAPI and PluginDesc are mirrored with #[repr(C)];
//   - state is plain C-layout bytes inside the host state buffer, never a Rust
//     heap object or a global;
//   - the service vtable and desc are immutable statics;
//   - init and on_reload share bind() so a reload re-subscribes and re-publishes
//     the service;
//   - logging formats into a fixed stack buffer instead of allocating.
// See README.md for the build command.

#![allow(non_camel_case_types)]

use core::ffi::{c_char, c_void};
use core::fmt::{self, Write};
use core::ptr;

type B32 = i32;

const PLUGIN_API_VERSION: u32 = 1;
const PLUGIN_LOG_INFO: u32 = 2;
const PLUGIN_LOG_WARN: u32 = 3;

const SERVICE_NAME: &[u8] = b"audio.mixer\0";
const SERVICE_VERSION: u32 = 1;
const PLAY_EVENT: &[u8] = b"audio.play\0";
const LOG_CHANNEL: &[u8] = b"audio\0";
const LOG_INIT: &[u8] = b"init\0";
const LOG_RELOADED: &[u8] = b"reloaded\0";
const LOG_REGISTER_FAILED: &[u8] = b"could not register audio.mixer\0";

const MAX_VOICES: usize = 8;
const SAMPLE_RATE: f32 = 48_000.0;
const MAX_BLOCK: usize = 256;
const TAU: f32 = 6.283_185_5;

#[repr(C)]
struct EventType {
    _private: [u8; 0],
}

#[repr(C)]
struct ThreadCtx {
    _private: [u8; 0],
}

#[repr(C)]
struct ServiceRef {
    slot: *mut *mut c_void,
}

type PluginEventFn =
    unsafe extern "C" fn(*mut ThreadCtx, *const EventType, *const c_void, *mut c_void);

#[repr(C)]
struct EngineAPI {
    api_version: u32,
    struct_size: u32,
    owner: u64,
    host: *mut c_void,

    log: unsafe extern "C" fn(*mut EngineAPI, u32, *const c_char, *const c_char),
    prof_zone_id: unsafe extern "C" fn(*mut EngineAPI, *const c_char) -> u16,

    event_register: unsafe extern "C" fn(*mut EngineAPI, *const c_char, usize) -> *mut EventType,
    event_subscribe:
        unsafe extern "C" fn(*mut EngineAPI, *mut EventType, PluginEventFn, *mut c_void) -> B32,
    event_post: unsafe extern "C" fn(*mut EngineAPI, *mut ThreadCtx, *mut EventType, *const c_void),

    service_register: unsafe extern "C" fn(*mut EngineAPI, *const c_char, u32, *mut c_void) -> B32,
    service_ref: unsafe extern "C" fn(*mut EngineAPI, *const c_char, u32, *mut ServiceRef) -> B32,

    job_submit: unsafe extern "C" fn(
        *mut EngineAPI,
        unsafe extern "C" fn(*mut ThreadCtx, *mut c_void),
        *const c_void,
        usize,
    ) -> B32,
    job_cancelled: unsafe extern "C" fn(*mut EngineAPI) -> B32,
}

#[repr(C)]
pub struct PluginDesc {
    api_version: u32,
    struct_size: u32,
    name: *const c_char,
    version: u32,
    state_size: usize,
    deps: [*const c_char; 8],
    init: Option<unsafe extern "C" fn(*mut EngineAPI, *mut c_void) -> B32>,
    update: Option<unsafe extern "C" fn(*mut ThreadCtx, *mut c_void, f32) -> B32>,
    shutdown: Option<unsafe extern "C" fn(*mut c_void)>,
    on_reload: Option<unsafe extern "C" fn(*mut EngineAPI, *mut c_void, *mut c_void) -> B32>,
    migrate: Option<unsafe extern "C" fn(*const c_void, u32, *mut c_void) -> B32>,
}

// One mixer voice. C-layout because a consumer of audio.mixer may pass its
// own array of voices to the vtable.
#[repr(C)]
#[derive(Copy, Clone)]
struct Voice {
    phase: f32,
    step: f32,
    volume: f32,
    remaining: f32,
}

impl Voice {
    const fn silent() -> Self {
        Self {
            phase: 0.0,
            step: 0.0,
            volume: 0.0,
            remaining: 0.0,
        }
    }
}

#[repr(C)]
#[derive(Copy, Clone)]
struct PlayEvent {
    freq_hz: f32,
    duration_s: f32,
    volume: f32,
}

// Persistent plugin state. Only plain data: the host allocates and copies it,
// and hot reload replaces the buffer, so no Rust owning pointer may live here.
#[repr(C)]
struct AudioState {
    api: *mut EngineAPI,
    voices: [Voice; MAX_VOICES],
    next_voice: u32,
    updates: u64,
    mixed_frames: u64,
    peak: f32,
}

// The service vtable works on caller-supplied voices, so it stays stateless.
#[repr(C)]
struct AudioVt {
    trigger: unsafe extern "C" fn(*mut Voice, f32, f32, f32) -> B32,
    mix: unsafe extern "C" fn(*mut Voice, u32, *mut f32, u32) -> f32,
    active_voices: unsafe extern "C" fn(*const Voice, u32) -> u32,
}

struct LogBuf {
    buf: [u8; 128],
    len: usize,
}

impl LogBuf {
    fn new() -> Self {
        Self {
            buf: [0; 128],
            len: 0,
        }
    }
}

impl fmt::Write for LogBuf {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        let bytes = s.as_bytes();
        let room = self.buf.len() - 1 - self.len;
        let n = room.min(bytes.len());
        self.buf[self.len..self.len + n].copy_from_slice(&bytes[..n]);
        self.len += n;
        Ok(())
    }
}

unsafe fn log_args(api: *mut EngineAPI, level: u32, args: fmt::Arguments<'_>) {
    if api.is_null() {
        return;
    }
    let mut out = LogBuf::new();
    let _ = out.write_fmt(args);
    out.buf[out.len] = 0;
    let log = (*api).log;
    log(
        api,
        level,
        LOG_CHANNEL.as_ptr() as *const c_char,
        out.buf.as_ptr() as *const c_char,
    );
}

unsafe fn log_lit(api: *mut EngineAPI, level: u32, msg: &[u8]) {
    if api.is_null() {
        return;
    }
    let log = (*api).log;
    log(
        api,
        level,
        LOG_CHANNEL.as_ptr() as *const c_char,
        msg.as_ptr() as *const c_char,
    );
}

fn triangle(phase: f32) -> f32 {
    let t = phase / TAU;
    let t = t - t.floor();
    4.0 * (t - 0.5).abs() - 1.0
}

unsafe extern "C" fn voice_trigger(
    voice: *mut Voice,
    freq_hz: f32,
    duration_s: f32,
    volume: f32,
) -> B32 {
    if voice.is_null() {
        return 0;
    }
    let freq = if freq_hz > 0.0 { freq_hz } else { 440.0 };
    let dur = if duration_s > 0.0 { duration_s } else { 0.25 };
    let vol = volume.clamp(0.0, 1.0);
    *voice = Voice {
        phase: 0.0,
        step: TAU * freq / SAMPLE_RATE,
        volume: vol,
        remaining: dur,
    };
    1
}

unsafe extern "C" fn voices_mix(voices: *mut Voice, count: u32, out: *mut f32, frames: u32) -> f32 {
    if voices.is_null() || out.is_null() || frames == 0 {
        return 0.0;
    }
    let mut peak = 0.0f32;
    for f in 0..frames {
        let mut sample = 0.0f32;
        for i in 0..count {
            let v = &mut *voices.add(i as usize);
            if v.remaining <= 0.0 {
                continue;
            }
            sample += triangle(v.phase) * v.volume;
            v.phase += v.step;
            if v.phase >= TAU {
                v.phase -= TAU;
            }
            v.remaining -= 1.0 / SAMPLE_RATE;
            if v.remaining <= 0.0 {
                v.remaining = 0.0;
            }
        }
        let s = sample.clamp(-1.0, 1.0);
        *out.add(f as usize) = s;
        let a = s.abs();
        if a > peak {
            peak = a;
        }
    }
    peak
}

unsafe extern "C" fn voices_active(voices: *const Voice, count: u32) -> u32 {
    if voices.is_null() {
        return 0;
    }
    let mut n = 0;
    for i in 0..count {
        if (*voices.add(i as usize)).remaining > 0.0 {
            n += 1;
        }
    }
    n
}

static VTABLE: AudioVt = AudioVt {
    trigger: voice_trigger,
    mix: voices_mix,
    active_voices: voices_active,
};

unsafe fn trigger_in_state(state: *mut AudioState, freq_hz: f32, duration_s: f32, volume: f32) {
    let s = &mut *state;
    let mut slot = MAX_VOICES;
    for i in 0..MAX_VOICES {
        if s.voices[i].remaining <= 0.0 {
            slot = i;
            break;
        }
    }
    if slot == MAX_VOICES {
        slot = (s.next_voice as usize) % MAX_VOICES;
        s.next_voice = s.next_voice.wrapping_add(1);
    }
    let _ = (VTABLE.trigger)(&mut s.voices[slot], freq_hz, duration_s, volume);
}

unsafe extern "C" fn on_play(
    _ctx: *mut ThreadCtx,
    _ty: *const EventType,
    payload: *const c_void,
    user: *mut c_void,
) {
    if payload.is_null() || user.is_null() {
        return;
    }
    let ev = ptr::read_unaligned(payload as *const PlayEvent);
    trigger_in_state(
        user as *mut AudioState,
        ev.freq_hz,
        ev.duration_s,
        ev.volume,
    );
}

unsafe fn bind(api: *mut EngineAPI, state: *mut c_void) -> bool {
    let vt = &VTABLE as *const AudioVt as *mut c_void;
    if ((*api).service_register)(
        api,
        SERVICE_NAME.as_ptr() as *const c_char,
        SERVICE_VERSION,
        vt,
    ) == 0
    {
        log_lit(api, PLUGIN_LOG_WARN, LOG_REGISTER_FAILED);
    }
    let ty = ((*api).event_register)(
        api,
        PLAY_EVENT.as_ptr() as *const c_char,
        core::mem::size_of::<PlayEvent>(),
    );
    if ty.is_null() {
        return true; // no event bus attached
    }
    ((*api).event_subscribe)(api, ty, on_play, state) != 0
}

unsafe extern "C" fn plugin_init(api: *mut EngineAPI, state: *mut c_void) -> B32 {
    if state.is_null() {
        return 0;
    }
    let s = &mut *(state as *mut AudioState);
    *s = AudioState {
        api,
        voices: [Voice::silent(); MAX_VOICES],
        next_voice: 0,
        updates: 0,
        mixed_frames: 0,
        peak: 0.0,
    };
    log_lit(api, PLUGIN_LOG_INFO, LOG_INIT);
    if bind(api, state) {
        1
    } else {
        0
    }
}

unsafe extern "C" fn plugin_update(_ctx: *mut ThreadCtx, state: *mut c_void, dt: f32) -> B32 {
    if state.is_null() {
        return 0;
    }
    let s = &mut *(state as *mut AudioState);
    if dt > 0.0 {
        let frames = ((dt * SAMPLE_RATE) as u32).min(MAX_BLOCK as u32);
        if frames != 0 {
            let mut out = [0.0f32; MAX_BLOCK];
            let peak = (VTABLE.mix)(
                s.voices.as_mut_ptr(),
                MAX_VOICES as u32,
                out.as_mut_ptr(),
                frames,
            );
            if peak > s.peak {
                s.peak = peak;
            }
            s.mixed_frames += frames as u64;
        }
    }
    s.updates += 1;
    if s.updates % 600 == 0 && !s.api.is_null() {
        let active = (VTABLE.active_voices)(s.voices.as_ptr(), MAX_VOICES as u32);
        log_args(
            s.api,
            PLUGIN_LOG_INFO,
            format_args!(
                "{} updates, {} active voices, peak {:.3}",
                s.updates, active, s.peak
            ),
        );
    }
    1
}

unsafe extern "C" fn plugin_shutdown(_state: *mut c_void) {}

unsafe extern "C" fn plugin_on_reload(
    api: *mut EngineAPI,
    _old_state: *mut c_void,
    new_state: *mut c_void,
) -> B32 {
    if new_state.is_null() {
        return 0;
    }
    // Same-size state was copied by the host; fix host pointers and rebind.
    let ns = &mut *(new_state as *mut AudioState);
    ns.api = api;
    log_lit(api, PLUGIN_LOG_INFO, LOG_RELOADED);
    if bind(api, new_state) {
        1
    } else {
        0
    }
}

// Raw pointers make PluginDesc !Sync, so the immutable desc lives in a
// single-threaded wrapper that only hands out its address.
struct DescCell(PluginDesc);
unsafe impl Sync for DescCell {}

static DESC: DescCell = DescCell(PluginDesc {
    api_version: PLUGIN_API_VERSION,
    struct_size: core::mem::size_of::<PluginDesc>() as u32,
    name: b"audio\0".as_ptr() as *const c_char,
    version: 1,
    state_size: core::mem::size_of::<AudioState>(),
    deps: [ptr::null(); 8],
    init: Some(plugin_init),
    update: Some(plugin_update),
    shutdown: Some(plugin_shutdown),
    on_reload: Some(plugin_on_reload),
    migrate: None,
});

#[no_mangle]
pub extern "C" fn plugin_get_desc() -> *mut PluginDesc {
    &DESC.0 as *const PluginDesc as *mut PluginDesc
}
