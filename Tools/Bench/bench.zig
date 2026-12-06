// SPDX-License-Identifier: BSL-1.0

//! The scheduler, timed: how many jobs a second it hands out, how long one
//! job takes from spawn to done, and how a parallel loop scales from no
//! workers to every core.
//!
//!   zig build bench                              timings, printed
//!   zig build bench -- --out jobs.json           and written as fluxion-bench-v1
//!   zig build bench -- --only scale --rounds 5   some of them, fewer times
//!
//! Every worker count is its own case (`-w0` is the caller alone, as in a
//! browser). The data is made from a fixed seed. Each round repeats its
//! operation until it has taken at least 30 ms; the figure reported is per
//! operation, the median and the 95th percentile of the rounds.

const std = @import("std");
const builtin = @import("builtin");
const jobs_lib = @import("fluxion_jobs");

const Allocator = std.mem.Allocator;
const Io = std.Io;
const Jobs = jobs_lib.Jobs;

const seed = 0x5eed_10b5;
/// Jobs spawned per operation in the throughput cases.
const burst = 10_000;
/// Items in the parallel loop, and how many each job takes.
const loop_items = 1 << 20;
const loop_grain = 1 << 14;
/// Links in the dependency chain.
const chain_length = 1000;
/// Leaves under one join in the fan-in case.
const fan_width = 256;

pub fn main(init: std.process.Init) !void {
    const gpa = init.gpa;
    const io = init.io;
    const arena = init.arena.allocator();
    const args = try init.minimal.args.toSlice(arena);

    var options: Options = .{};
    var out_path: ?[]const u8 = null;
    var i: usize = 1;
    while (i < args.len) : (i += 1) {
        const a = args[i];
        const value = if (i + 1 < args.len) args[i + 1] else "";
        if (std.mem.eql(u8, a, "--out")) {
            out_path = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--only")) {
            options.only = value;
            i += 1;
        } else if (std.mem.eql(u8, a, "--rounds")) {
            options.rounds = std.math.clamp(try std.fmt.parseInt(usize, value, 10), 1, max_rounds);
            i += 1;
        } else if (std.mem.eql(u8, a, "--quick")) {
            options.rounds = 5;
        } else {
            std.debug.print("unknown argument: {s}\n", .{a});
            return error.BadArgument;
        }
    }

    var stdout_buffer: [4096]u8 = undefined;
    var stdout: Io.File.Writer = .init(.stdout(), io, &stdout_buffer);
    const out = &stdout.interface;
    defer out.flush() catch {};

    var report: Report = .{ .gpa = arena, .out = out, .options = options };
    try out.print("{s:<34}{s:>12}{s:>12}{s:>8}  {s}\n", .{ "case", "median", "p95", "spread", "figures" });

    // 0, 1, 2, 4, ... and every spare core.
    const cores = @max(std.Thread.getCpuCount() catch 1, 1);
    var worker_counts: std.ArrayList(u32) = .empty;
    {
        var n: u32 = 0;
        while (n < cores - 1) : (n = if (n == 0) 1 else n * 2) try worker_counts.append(arena, n);
        try worker_counts.append(arena, @intCast(cores - 1));
    }

    const counters = try arena.alloc(u64, burst);
    @memset(counters, 0);

    var prng: std.Random.DefaultPrng = .init(seed);
    const loop_data = try arena.alloc(f32, loop_items);
    for (loop_data) |*x| x.* = prng.random().float(f32) * 100;

    var loop_alone_ns: u64 = 0;
    for (worker_counts.items) |workers| {
        // Throughput: ten thousand jobs that do almost nothing, then a wait
        // for all of them - the scheduler's own cost, per job.
        const throughput_name = try std.fmt.allocPrint(arena, "throughput-10k-w{d}", .{workers});
        if (report.wants(throughput_name)) {
            var jobs = try makeJobs(gpa, io, workers, burst + 64);
            defer jobs.deinit();
            var ctx: BurstCase = .{ .jobs = &jobs, .counters = counters };
            const t = try timeRepeated(io, options.rounds, &ctx, BurstCase.run);
            try report.add(throughput_name, t, 0, try std.fmt.allocPrint(arena, "\"workers\": {d}, \"jobs\": {d}, \"ns_per_job\": {d:.1}, \"jobs_per_s\": {d:.0}", .{
                jobs.workerCount(), burst, nsPer(t, burst), perSecond(t, burst),
            }));
        }

        // Latency: one job spawned and waited for, alone. With workers, one
        // of them is woken for it, or the waiter runs it itself.
        const latency_name = try std.fmt.allocPrint(arena, "latency-spawn-wait-w{d}", .{workers});
        if (report.wants(latency_name)) {
            var jobs = try makeJobs(gpa, io, workers, 64);
            defer jobs.deinit();
            var ctx: LatencyCase = .{ .jobs = &jobs, .counter = &counters[0] };
            const t = try timeRepeated(io, options.rounds, &ctx, LatencyCase.run);
            try report.add(latency_name, t, 0, try std.fmt.allocPrint(arena, "\"workers\": {d}, \"round_trips\": {d}, \"ns_per_round_trip\": {d:.1}", .{
                jobs.workerCount(), LatencyCase.trips, nsPer(t, LatencyCase.trips),
            }));
        }

        // Scaling: a million items of real arithmetic, in jobs of sixteen
        // thousand, with `parallel.forEach`.
        const scale_name = try std.fmt.allocPrint(arena, "scale-foreach-1m-w{d}", .{workers});
        if (report.wants(scale_name)) {
            var jobs = try makeJobs(gpa, io, workers, 256);
            defer jobs.deinit();
            var ctx: LoopCase = .{ .jobs = &jobs, .data = loop_data };
            const t = try timeRepeated(io, options.rounds, &ctx, LoopCase.run);
            if (workers == 0) loop_alone_ns = t.ns_median;
            const speedup = if (loop_alone_ns == 0) 0 else @as(f64, @floatFromInt(loop_alone_ns)) / @as(f64, @floatFromInt(@max(t.ns_median, 1)));
            try report.add(scale_name, t, loop_items * @sizeOf(f32), try std.fmt.allocPrint(arena, "\"workers\": {d}, \"threads\": {d}, \"items\": {d}, \"jobs\": {d}, \"ns_per_item\": {d:.3}, \"speedup_vs_w0\": {d:.2}, \"efficiency\": {d:.2}", .{
                jobs.workerCount(),                                        jobs.workerCount() + 1, loop_items, loop_items / loop_grain, nsPer(t, loop_items), speedup,
                speedup / @as(f64, @floatFromInt(jobs.workerCount() + 1)),
            }));
        }

        // Fork-join latency, the way the 2D physics solver uses it every
        // frame: a phase is sixteen small chunks spawned one by one and
        // waited for in order, and a step is eight phases back to back.
        const forrange_name = try std.fmt.allocPrint(arena, "forrange-16x8-w{d}", .{workers});
        if (report.wants(forrange_name)) {
            var jobs = try makeJobs(gpa, io, workers, 256);
            defer jobs.deinit();
            var ctx: ForRangeCase = .{ .jobs = &jobs, .data = loop_data[0 .. ForRangeCase.chunks * ForRangeCase.grain] };
            const t = try timeRepeated(io, options.rounds, &ctx, ForRangeCase.run);
            try report.add(forrange_name, t, 0, try std.fmt.allocPrint(arena, "\"workers\": {d}, \"phases\": {d}, \"chunks\": {d}, \"ns_per_phase\": {d:.1}", .{
                jobs.workerCount(), ForRangeCase.phases, ForRangeCase.chunks, nsPer(t, ForRangeCase.phases),
            }));
        }

        // Dependencies: a chain of a thousand, each after the one before -
        // nothing can run in parallel, so this is the cost of an edge.
        const chain_name = try std.fmt.allocPrint(arena, "chain-1000-w{d}", .{workers});
        if (report.wants(chain_name)) {
            var jobs = try makeJobs(gpa, io, workers, chain_length + 64);
            defer jobs.deinit();
            var ctx: ChainCase = .{ .jobs = &jobs, .counters = counters };
            const t = try timeRepeated(io, options.rounds, &ctx, ChainCase.run);
            try report.add(chain_name, t, 0, try std.fmt.allocPrint(arena, "\"workers\": {d}, \"jobs\": {d}, \"ns_per_job\": {d:.1}", .{
                jobs.workerCount(), chain_length, nsPer(t, chain_length),
            }));
        }

        // Fan-in: 256 leaves and one job after all of them, as a frame's
        // systems feeding a render submit.
        const fan_name = try std.fmt.allocPrint(arena, "fan-in-256-w{d}", .{workers});
        if (report.wants(fan_name)) {
            var jobs = try makeJobs(gpa, io, workers, fan_width + 64);
            defer jobs.deinit();
            var ctx: FanCase = .{ .jobs = &jobs, .counters = counters };
            const t = try timeRepeated(io, options.rounds, &ctx, FanCase.run);
            try report.add(fan_name, t, 0, try std.fmt.allocPrint(arena, "\"workers\": {d}, \"jobs\": {d}, \"ns_per_job\": {d:.1}", .{
                jobs.workerCount(), fan_width + 1, nsPer(t, fan_width + 1),
            }));
        }
    }

    std.mem.doNotOptimizeAway(counters.ptr);
    if (out_path) |path| try report.write(io, path, "jobs");
}

/// A scheduler with exactly `workers` threads besides the caller; none
/// means no `Io`, the browser's way.
fn makeJobs(gpa: Allocator, io: Io, workers: u32, capacity: u32) !Jobs {
    return Jobs.init(gpa, .{
        .io = if (workers == 0) null else io,
        .workers = .{ .count = workers },
        .capacity = capacity,
        .edges = @max(capacity, fan_width + 64),
    });
}

fn bump(counter: *u64) void {
    counter.* +%= 1;
}

const BurstCase = struct {
    jobs: *Jobs,
    counters: []u64,

    fn run(self: *BurstCase) !void {
        for (self.counters) |*c| _ = try self.jobs.spawn(bump, .{c});
        self.jobs.waitAll();
    }
};

const LatencyCase = struct {
    jobs: *Jobs,
    counter: *u64,

    /// Round trips per operation, so one operation is long enough to time.
    const trips = 100;

    fn run(self: *LatencyCase) !void {
        for (0..trips) |_| {
            const h = try self.jobs.spawn(bump, .{self.counter});
            self.jobs.wait(h);
        }
    }
};

const LoopCase = struct {
    jobs: *Jobs,
    data: []f32,

    fn chunk(data: []f32, begin: usize, end: usize) void {
        for (data[begin..end]) |*x| {
            var v = x.*;
            inline for (0..8) |_| v = @sqrt(v * 1.0001 + 1.5) * 3.0;
            x.* = v;
        }
    }

    fn run(self: *LoopCase) !void {
        try jobs_lib.parallel.forEach(self.jobs, self.data.len, loop_grain, self.data, chunk);
        std.mem.doNotOptimizeAway(self.data.ptr);
    }
};

const ForRangeCase = struct {
    jobs: *Jobs,
    data: []f32,

    const phases = 8;
    const chunks = 16;
    const grain = 256;

    fn run(self: *ForRangeCase) !void {
        for (0..phases) |_| {
            var handles: [chunks]jobs_lib.Handle = undefined;
            for (&handles, 0..) |*h, c| h.* = try self.jobs.spawn(LoopCase.chunk, .{ self.data, c * grain, (c + 1) * grain });
            for (handles) |h| self.jobs.wait(h);
        }
        std.mem.doNotOptimizeAway(self.data.ptr);
    }
};

const ChainCase = struct {
    jobs: *Jobs,
    counters: []u64,

    fn run(self: *ChainCase) !void {
        var previous: jobs_lib.Handle = .none;
        for (self.counters[0..chain_length]) |*c| {
            previous = try self.jobs.spawnAfter(&.{previous}, bump, .{c});
        }
        self.jobs.wait(previous);
    }
};

const FanCase = struct {
    jobs: *Jobs,
    counters: []u64,

    fn run(self: *FanCase) !void {
        var leaves: [fan_width]jobs_lib.Handle = undefined;
        for (&leaves, self.counters[0..fan_width]) |*h, *c| h.* = try self.jobs.spawn(bump, .{c});
        const join = try self.jobs.spawnAfter(&leaves, bump, .{&self.counters[fan_width]});
        self.jobs.wait(join);
    }
};

fn perSecond(t: Timing, n: u64) f64 {
    return @as(f64, @floatFromInt(n)) / (@as(f64, @floatFromInt(@max(t.ns_median, 1))) / 1e9);
}

// -------------------------------------------------------------------------
// Timing and the report
// -------------------------------------------------------------------------

const max_rounds = 32;
const round_ns = 30 * std.time.ns_per_ms;

const Options = struct {
    rounds: usize = 9,
    only: ?[]const u8 = null,
};

const Timing = struct {
    ns_median: u64,
    ns_p95: u64,
    iters: u64,
};

fn nanosSince(io: Io, start: Io.Timestamp) u64 {
    const elapsed = start.durationTo(Io.Timestamp.now(io, .awake));
    return @intCast(elapsed.nanoseconds);
}

/// `op` run back to back: enough times a round to take 30 ms, once first
/// to warm up and to find how many that is.
fn timeRepeated(io: Io, rounds: usize, ctx: anytype, comptime op: anytype) !Timing {
    const start = Io.Timestamp.now(io, .awake);
    try op(ctx);
    const once = @max(nanosSince(io, start), 1);
    const reps: u64 = @max(1, round_ns / once);

    var samples: [max_rounds]u64 = undefined;
    for (samples[0..rounds]) |*sample| {
        const t = Io.Timestamp.now(io, .awake);
        for (0..reps) |_| try op(ctx);
        sample.* = nanosSince(io, t) / reps;
    }
    return summarise(samples[0..rounds], reps * rounds);
}

/// `op` timed alone, with `setup` before and `teardown` after each one left
/// out of the clock: for an operation that uses up what it works on.
fn timeWithSetup(
    io: Io,
    rounds: usize,
    initial: anytype,
    comptime setup: anytype,
    comptime op: anytype,
    comptime teardown: anytype,
) !Timing {
    var ctx = initial;
    const once = blk: {
        try setup(&ctx);
        defer teardown(&ctx);
        const t = Io.Timestamp.now(io, .awake);
        try op(&ctx);
        break :blk @max(nanosSince(io, t), 1);
    };
    const reps: u64 = @max(1, round_ns / once);

    var samples: [max_rounds]u64 = undefined;
    for (samples[0..rounds]) |*sample| {
        var total: u64 = 0;
        for (0..reps) |_| {
            try setup(&ctx);
            defer teardown(&ctx);
            const t = Io.Timestamp.now(io, .awake);
            try op(&ctx);
            total += nanosSince(io, t);
        }
        sample.* = total / reps;
    }
    return summarise(samples[0..rounds], reps * rounds);
}

fn summarise(samples: []u64, iters: u64) Timing {
    std.mem.sort(u64, samples, {}, std.sort.asc(u64));
    const p95_index = @min(samples.len - 1, (samples.len * 95 + 99) / 100 - 1);
    return .{ .ns_median = samples[samples.len / 2], .ns_p95 = samples[p95_index], .iters = iters };
}

fn nsPer(t: Timing, n: u64) f64 {
    return @as(f64, @floatFromInt(t.ns_median)) / @as(f64, @floatFromInt(n));
}

fn mbPerSecond(t: Timing, bytes: u64) f64 {
    return @as(f64, @floatFromInt(bytes)) / (@as(f64, @floatFromInt(@max(t.ns_median, 1))) / 1e9) / 1e6;
}

fn perEntity(arena: Allocator, t: Timing, n: u64) ![]const u8 {
    const per_second = @as(f64, @floatFromInt(n)) / (@as(f64, @floatFromInt(@max(t.ns_median, 1))) / 1e9);
    return std.fmt.allocPrint(arena, "\"entities\": {d}, \"ns_per_entity\": {d:.2}, \"entities_per_s\": {d:.0}", .{ n, nsPer(t, n), per_second });
}

const Result = struct {
    name: []const u8,
    timing: Timing,
    bytes: u64,
    /// JSON members for `extra`, past `spread_pct`.
    extra: []const u8,
};

const Report = struct {
    gpa: Allocator,
    out: *Io.Writer,
    options: Options,
    results: std.ArrayList(Result) = .empty,

    fn wants(self: *const Report, name: []const u8) bool {
        const o = self.options.only orelse return true;
        return std.mem.indexOf(u8, name, o) != null;
    }

    fn add(self: *Report, name: []const u8, timing: Timing, bytes: u64, extra: []const u8) !void {
        try self.results.append(self.gpa, .{ .name = name, .timing = timing, .bytes = bytes, .extra = extra });
        try self.out.print("{s:<34}{d:>9.3} ms{d:>9.3} ms{d:>7.1}%  {s}\n", .{
            name,
            @as(f64, @floatFromInt(timing.ns_median)) / 1e6,
            @as(f64, @floatFromInt(timing.ns_p95)) / 1e6,
            spreadPct(timing),
            extra,
        });
        try self.out.flush();
    }

    fn write(self: *const Report, io: Io, path: []const u8, lib: []const u8) !void {
        var j: Io.Writer.Allocating = .init(self.gpa);
        defer j.deinit();
        const w = &j.writer;
        try w.print("{{\"schema\": \"fluxion-bench-v1\", \"lib\": \"{s}\", \"machine\": {{\"cpu\": \"{s}\", \"arch\": \"{s}\", \"threads\": {d}}}, \"optimize\": \"{s}\", \"rounds\": {d},\n \"results\": [\n", .{
            lib, builtin.cpu.model.name, @tagName(builtin.cpu.arch), std.Thread.getCpuCount() catch 1, @tagName(builtin.mode), self.options.rounds,
        });
        for (self.results.items, 0..) |r, k| {
            try w.print("  {{\"lib\": \"{s}\", \"case\": \"{s}\", \"better\": \"lower\", \"ns_median\": {d}, \"ns_p95\": {d}, \"bytes\": {d}, \"iters\": {d}, \"extra\": {{\"spread_pct\": {d:.2}{s}{s}}}}}{s}\n", .{
                lib,                 r.name,                             r.timing.ns_median, r.timing.ns_p95,                                 r.bytes, r.timing.iters,
                spreadPct(r.timing), if (r.extra.len != 0) ", " else "", r.extra,            if (k + 1 < self.results.items.len) "," else "",
            });
        }
        try w.writeAll(" ]}\n");
        try Io.Dir.cwd().writeFile(io, .{ .sub_path = path, .data = j.written() });
        try self.out.print("wrote {s}\n", .{path});
    }
};

fn spreadPct(t: Timing) f64 {
    const median: f64 = @floatFromInt(@max(t.ns_median, 1));
    return 100 * (@as(f64, @floatFromInt(t.ns_p95)) - median) / median;
}
