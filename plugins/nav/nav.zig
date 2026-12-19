// Zig example plugin: a small grid navigation service.
//
// Game-engine task: shortest-path queries on a tile grid (BFS), exposed as the
// service nav.path, plus a nav.goal event that retargets the demo agent. The
// example shows how a Zig shared library speaks the C plugin ABI:
//   - EngineAPI, PluginDesc and the service vtable mirror plugin/plugin.h in
//     plain extern structs (no runtime, no allocator, no libc needed);
//   - state lives in the host state buffer and contains only C-layout bytes;
//   - the vtable and desc are immutable globals, never mutated at runtime;
//   - init and on_reload share bind(), which re-publishes the vtable and
//     re-subscribes the event under the plugin's new state.
// See README.md for the build command.

const nav_w: u32 = 16;
const nav_h: u32 = 16;
const max_cells: usize = 1024;
const max_path: usize = nav_w * nav_h;

const plugin_api_version: u32 = 1;
const log_info: u32 = 2;
const log_warn: u32 = 3;

const ThreadCtx = opaque {};
const EventType = opaque {};

const EventFn = *const fn (
    *ThreadCtx,
    *const EventType,
    ?*const anyopaque,
    ?*anyopaque,
) callconv(.c) void;

const EngineAPI = extern struct {
    api_version: u32,
    struct_size: u32,
    owner: u64,
    host: ?*anyopaque,

    log: *const fn (
        *EngineAPI,
        u32,
        ?[*:0]const u8,
        ?[*:0]const u8,
    ) callconv(.c) void,
    prof_zone_id: *const fn (*EngineAPI, ?[*:0]const u8) callconv(.c) u16,

    event_register: *const fn (
        *EngineAPI,
        ?[*:0]const u8,
        usize,
    ) callconv(.c) ?*EventType,
    event_subscribe: *const fn (
        *EngineAPI,
        *EventType,
        EventFn,
        ?*anyopaque,
    ) callconv(.c) i32,
    event_post: *const fn (
        *EngineAPI,
        *ThreadCtx,
        *EventType,
        ?*const anyopaque,
    ) callconv(.c) void,

    service_register: *const fn (
        *EngineAPI,
        ?[*:0]const u8,
        u32,
        ?*anyopaque,
    ) callconv(.c) i32,
    service_ref: *const fn (
        *EngineAPI,
        ?[*:0]const u8,
        u32,
        ?*anyopaque,
    ) callconv(.c) i32,

    job_submit: *const fn (
        *EngineAPI,
        *const fn (*ThreadCtx, ?*anyopaque) callconv(.c) void,
        ?*const anyopaque,
        usize,
    ) callconv(.c) i32,
    job_cancelled: *const fn (*EngineAPI) callconv(.c) i32,
};

const PluginDesc = extern struct {
    api_version: u32,
    struct_size: u32,
    name: [*:0]const u8,
    version: u32,
    state_size: usize,
    deps: [8]?[*:0]const u8,
    init: ?*const fn (*EngineAPI, ?*anyopaque) callconv(.c) i32,
    update: ?*const fn (*ThreadCtx, ?*anyopaque, f32) callconv(.c) i32,
    shutdown: ?*const fn (?*anyopaque) callconv(.c) void,
    on_reload: ?*const fn (*EngineAPI, ?*anyopaque, ?*anyopaque) callconv(.c) i32,
    migrate: ?*const fn (?*const anyopaque, u32, ?*anyopaque) callconv(.c) i32,
};

const NavGoal = extern struct {
    x: u32,
    y: u32,
};

const NavState = extern struct {
    api: ?*EngineAPI,
    grid: [nav_w * nav_h]u8,
    goal_x: u32,
    goal_y: u32,
    updates: u32,
    last_len: u32,
    pad: u32,
};

// find_path writes packed cells (x | y << 16) from start to goal, including
// both ends, and returns the number of cells written; 0 if unreachable or if
// cap is too small.
const NavVt = extern struct {
    find_path: *const fn (
        [*]const u8,
        u32,
        u32,
        u32,
        u32,
        u32,
        u32,
        [*]u32,
        u32,
    ) callconv(.c) u32,
};

fn findPath(
    grid: [*]const u8,
    w: u32,
    h: u32,
    sx: u32,
    sy: u32,
    gx: u32,
    gy: u32,
    out: [*]u32,
    cap: u32,
) callconv(.c) u32 {
    if (w == 0 or h == 0 or cap == 0) return 0;
    const cells64: u64 = @as(u64, w) * @as(u64, h);
    if (cells64 > max_cells or sx >= w or sy >= h or gx >= w or gy >= h) return 0;
    const cells: usize = @intCast(cells64);
    const start: usize = @intCast(@as(u64, sy) * @as(u64, w) + @as(u64, sx));
    const goal: usize = @intCast(@as(u64, gy) * @as(u64, w) + @as(u64, gx));
    if (grid[start] != 0 or grid[goal] != 0) return 0;

    var parent: [max_cells]i32 = undefined;
    var i: usize = 0;
    while (i < cells) : (i += 1) parent[i] = -1;
    var queue: [max_cells]u32 = undefined;
    var head: usize = 0;
    var tail: usize = 1;
    queue[0] = @intCast(start);
    parent[start] = @intCast(start);

    const wi: i32 = @intCast(w);
    const hi: i32 = @intCast(h);
    while (head < tail) {
        const cur = queue[head];
        head += 1;
        if (@as(usize, cur) == goal) break;
        const cx: i32 = @intCast(cur % w);
        const cy: i32 = @intCast(cur / w);
        var dir: usize = 0;
        while (dir < 4) : (dir += 1) {
            var nx = cx;
            var ny = cy;
            switch (dir) {
                0 => nx -= 1,
                1 => nx += 1,
                2 => ny -= 1,
                else => ny += 1,
            }
            if (nx < 0 or ny < 0 or nx >= wi or ny >= hi) continue;
            const next: usize = @intCast(@as(u32, @intCast(ny)) * w + @as(u32, @intCast(nx)));
            if (grid[next] != 0 or parent[next] != -1) continue;
            parent[next] = @intCast(cur);
            queue[tail] = @intCast(next);
            tail += 1;
        }
    }
    if (parent[goal] == -1) return 0;

    var rev: [max_cells]u32 = undefined;
    var count: usize = 0;
    var cur: u32 = @intCast(goal);
    while (true) {
        rev[count] = cur;
        count += 1;
        if (@as(usize, cur) == start) break;
        cur = @intCast(parent[cur]);
    }
    if (count > cap) return 0;
    i = 0;
    while (i < count) : (i += 1) {
        const cell = rev[count - 1 - i];
        const x = cell % w;
        const y = cell / w;
        out[i] = x | (y << 16);
    }
    return @intCast(count);
}

const g_vt: NavVt = .{ .find_path = findPath };

fn logMsg(api: *EngineAPI, level: u32, msg: [*:0]const u8) void {
    api.log(api, level, "nav", msg);
}

fn appendU32(buf: []u8, start: usize, value_in: u32) usize {
    var value = value_in;
    var tmp: [10]u8 = undefined;
    var n: usize = 0;
    if (value == 0) {
        tmp[0] = '0';
        n = 1;
    } else {
        while (value > 0) {
            tmp[n] = @intCast('0' + (value % 10));
            n += 1;
            value /= 10;
        }
    }
    var pos = start;
    var i = n;
    while (i > 0) {
        i -= 1;
        buf[pos] = tmp[i];
        pos += 1;
    }
    return pos;
}

fn logPath(api: *EngineAPI, updates: u32, len: u32) void {
    var buf: [96]u8 = undefined;
    var pos: usize = 0;
    const a = "path length ";
    @memcpy(buf[pos..][0..a.len], a);
    pos += a.len;
    pos = appendU32(&buf, pos, len);
    const b = " at update ";
    @memcpy(buf[pos..][0..b.len], b);
    pos += b.len;
    pos = appendU32(&buf, pos, updates);
    buf[pos] = 0;
    api.log(api, log_info, "nav", @ptrCast(&buf));
}

fn bind(api: *EngineAPI, state: *NavState) bool {
    const vt_ptr: ?*anyopaque = @ptrCast(@constCast(&g_vt));
    if (api.service_register(api, "nav.path", 1, vt_ptr) == 0) {
        logMsg(api, log_warn, "could not register nav.path");
    }
    const ty = api.event_register(api, "nav.goal", @sizeOf(NavGoal)) orelse return true;
    return api.event_subscribe(api, ty, &onGoal, @ptrCast(state)) != 0;
}

fn onGoal(
    ctx: *ThreadCtx,
    ty: *const EventType,
    payload: ?*const anyopaque,
    user: ?*anyopaque,
) callconv(.c) void {
    _ = ctx;
    _ = ty;
    const p = payload orelse return;
    const u = user orelse return;
    const ev: *const NavGoal = @ptrCast(@alignCast(p));
    const state: *NavState = @ptrCast(@alignCast(u));
    if (ev.x < nav_w and ev.y < nav_h) {
        state.goal_x = ev.x;
        state.goal_y = ev.y;
    }
}

fn initPlugin(api: *EngineAPI, state_ptr: ?*anyopaque) callconv(.c) i32 {
    const p = state_ptr orelse return 0;
    const state: *NavState = @ptrCast(@alignCast(p));
    state.* = .{
        .api = api,
        .grid = undefined,
        .goal_x = nav_w - 1,
        .goal_y = nav_h - 1,
        .updates = 0,
        .last_len = 0,
        .pad = 0,
    };
    @memset(&state.grid, 0);
    // One wall with two gaps: the agent has to route around it.
    var y: u32 = 0;
    while (y < nav_h) : (y += 1) {
        if (y != 3 and y != 12) state.grid[y * nav_w + 7] = 1;
    }
    logMsg(api, log_info, "init");
    return if (bind(api, state)) 1 else 0;
}

fn updatePlugin(ctx: *ThreadCtx, state_ptr: ?*anyopaque, dt: f32) callconv(.c) i32 {
    _ = ctx;
    _ = dt;
    const p = state_ptr orelse return 0;
    const state: *NavState = @ptrCast(@alignCast(p));
    state.updates +%= 1;
    if (state.updates % 60 == 0) {
        var path: [max_path]u32 = undefined;
        const n = findPath(
            state.grid[0..].ptr,
            nav_w,
            nav_h,
            0,
            0,
            state.goal_x,
            state.goal_y,
            path[0..].ptr,
            @intCast(path.len),
        );
        if (n != state.last_len) {
            state.last_len = n;
            if (state.api) |api| logPath(api, state.updates, n);
        }
    }
    return 1;
}

fn shutdownPlugin(state_ptr: ?*anyopaque) callconv(.c) void {
    _ = state_ptr;
}

fn reloadPlugin(api: *EngineAPI, old_state: ?*anyopaque, new_state: ?*anyopaque) callconv(.c) i32 {
    _ = old_state; // same-size state was already copied by the host
    const p = new_state orelse return 0;
    const state: *NavState = @ptrCast(@alignCast(p));
    state.api = api;
    logMsg(api, log_info, "reloaded");
    return if (bind(api, state)) 1 else 0;
}

const g_desc: PluginDesc = .{
    .api_version = plugin_api_version,
    .struct_size = @sizeOf(PluginDesc),
    .name = "nav",
    .version = 1,
    .state_size = @sizeOf(NavState),
    .deps = .{ null, null, null, null, null, null, null, null },
    .init = &initPlugin,
    .update = &updatePlugin,
    .shutdown = &shutdownPlugin,
    .on_reload = &reloadPlugin,
    .migrate = null,
};

// The one exported symbol. Zig's `export` uses the C calling convention.
export fn plugin_get_desc() *PluginDesc {
    return @constCast(&g_desc);
}
