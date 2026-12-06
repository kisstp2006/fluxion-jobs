// SPDX-License-Identifier: BSL-1.0

//! Work, handed out and waited for.
//!
//! ```zig
//! var jobs: Jobs = try .init(gpa, .{ .io = io });
//! defer jobs.deinit();
//!
//! const a = try jobs.spawn(decode, .{&texture});
//! const b = try jobs.spawn(decode, .{&normal_map});
//! const upload = try jobs.spawnAfter(&.{ a, b }, upload, .{&material});
//! jobs.wait(upload);
//! ```
//!
//! **A job is a function and its arguments, copied into a slot.** Nothing is
//! allocated when one is spawned: the arguments go into a fixed payload in the
//! slot, the slot goes onto a ready queue, and a worker takes it from there.
//!
//! **A handle stays valid after the job is done**, and says so. A slot is
//! reused once its job finishes, but its generation steps when it is, so a
//! handle to a finished job is never mistaken for the job that took its slot.
//!
//! **Waiting helps.** A thread that waits for a job does not sleep while
//! there is work in the queue: it runs whatever is ready, which is what keeps
//! a frame that waits on its own jobs from leaving a core idle - and what
//! makes the whole thing work with no workers at all.
//!
//! **No workers is a mode, not a failure.** Without an `Io` there are none,
//! and nothing is locked: every job runs on the thread that waits for it, or
//! on the one that calls `runOne`. That is the browser. A game built for
//! `wasm32-freestanding` calls `runUpTo` from its frame callback, spends as
//! much of the frame on jobs as it likes, and hands the rest back to the page
//! - the same code, the same jobs, the same handles as on a machine with
//! sixteen cores.
//!
//! Underneath is the C core
//! (`Code/Foundation/Threading/Implementation/fluxion_jobs.c`, the same one C,
//! C# and C3 use): lock-free slots and ready queue, workers that spin briefly before
//! they sleep and are woken only as many at a time as there is work for, and
//! a waiter woken only by the job it waits on. With an `Io` the workers are
//! the C core's own threads; the `Io` says "threads may be used here", and
//! nothing parks on it.

const std = @import("std");
const builtin = @import("builtin");
const Allocator = std.mem.Allocator;
const Io = std.Io;

const id = @import("fluxion_id");
const native = @import("native.zig");

const Jobs = @This();

/// Whether this target can run worker threads at all. False for a wasm
/// module without shared memory, and for `-fsingle-threaded` builds; the
/// scheduler still works there, with `workers = 0` whatever was asked for.
pub const threads_available = !builtin.single_threaded and switch (builtin.target.os.tag) {
    .freestanding, .other, .uefi, .wasi => false,
    .emscripten => std.Target.wasm.featureSetHas(builtin.target.cpu.features, .atomics),
    else => true,
};

/// The most bytes a job's arguments may take. Pass a pointer to anything
/// bigger.
pub const payload_len = native.payload_size;

pub const Options = struct {
    /// Whether worker threads may be used. Without one there are no workers,
    /// and the scheduler may only be touched from the thread that made it.
    io: ?Io = null,
    workers: Workers = .auto,
    /// How many jobs may be in flight - spawned and not yet finished - at
    /// once. `error.TooManyJobs` past this, rather than a heap allocation
    /// in the middle of a frame.
    capacity: u32 = 4096,
    /// How many dependency edges may be in flight. A job that waits on
    /// three others is three edges.
    edges: u32 = 8192,

    pub const Workers = union(enum) {
        /// One fewer than the machine has cores, leaving one for the thread
        /// that spawns. Zero where threads are not available or no `Io` was
        /// given.
        auto,
        /// Exactly this many. Zero is allowed and means "the caller runs
        /// everything", which is also what a target without threads gets.
        count: u32,
    };
};

pub const Error = error{
    /// Every slot is taken. Wait for something to finish, or ask for more
    /// capacity.
    TooManyJobs,
    /// Every edge is taken.
    TooManyEdges,
} || Allocator.Error;

/// What a handle points into. The slots themselves live in the C core.
pub const Slot = opaque {};

/// A job, from `spawn` until `wait` or `isDone` says it finished.
pub const Handle = id.handle.Handle(Slot);

/// The C core's scheduler.
core: *native.Core,
/// Where its memory came from, kept where the core can call it.
gpa: *Allocator,

// -------------------------------------------------------------------------
// Starting and stopping
// -------------------------------------------------------------------------

pub fn init(gpa: Allocator, options: Options) Error!Jobs {
    const box = try gpa.create(Allocator);
    errdefer gpa.destroy(box);
    box.* = gpa;

    const threaded = threads_available and options.io != null;
    var o: native.Options = undefined;
    native.fx_jobs_options_init(&o);
    o.workers = if (!threaded) 0 else switch (options.workers) {
        .auto => native.workers_auto,
        .count => |n| n,
    };
    o.flags = if (threaded) native.thread_safe else 0;
    o.capacity = options.capacity;
    o.edges = options.edges;
    o.allocator = .{ .alloc = allocate, .free = release, .context = box };

    var core: ?*native.Core = null;
    return switch (native.fx_jobs_create(&o, &core)) {
        .ok => .{ .core = core.?, .gpa = box },
        // Past what one allocation can hold, which is what this means too.
        else => error.OutOfMemory,
    };
}

/// Finish every job, stop the workers, and give the memory back. Jobs still
/// in flight are run to completion first; nothing is dropped.
pub fn deinit(self: *Jobs) void {
    self.waitAll();
    native.fx_jobs_destroy(self.core);
    const gpa = self.gpa.*;
    gpa.destroy(self.gpa);
    self.* = undefined;
}

/// How many worker threads there are, or will be once the first job is
/// spawned. Zero where the caller runs everything.
pub fn workerCount(self: *const Jobs) usize {
    return native.fx_jobs_worker_count(self.core);
}

// -------------------------------------------------------------------------
// Spawning
// -------------------------------------------------------------------------

/// Run `function(args...)` on some thread, some time from now.
///
/// `args` is a tuple, copied into the job; `@sizeOf` it must be at most
/// `payload_len`. Anything bigger is passed by pointer, and the caller keeps
/// it alive until the job is done.
pub fn spawn(self: *Jobs, comptime function: anytype, args: anytype) Error!Handle {
    return self.spawnAfter(&.{}, function, args);
}

/// Like `spawn`, but the job does not start until every job in `after` has
/// finished. Handles to jobs already done are fine, and cost nothing.
pub fn spawnAfter(
    self: *Jobs,
    after: []const Handle,
    comptime function: anytype,
    args: anytype,
) Error!Handle {
    const Args = @TypeOf(args);
    comptime {
        if (@sizeOf(Args) > payload_len) {
            @compileError("fluxion-jobs: the arguments of " ++ @typeName(@TypeOf(function)) ++
                " take more than " ++ std.fmt.comptimePrint("{d}", .{payload_len}) ++
                " bytes; pass a pointer to them instead");
        }
        if (@alignOf(Args) > native.payload_align) {
            @compileError("fluxion-jobs: arguments need alignment above 64; pass a pointer to them instead");
        }
    }

    const Shim = struct {
        fn run(payload: ?*anyopaque) callconv(.c) void {
            const stored: *const Args = @ptrCast(@alignCast(payload.?));
            @call(.auto, function, stored.*);
        }
    };

    var out: native.Handle = 0;
    const status = native.fx_jobs_spawn_after(
        self.core,
        @ptrCast(after.ptr),
        after.len,
        Shim.run,
        if (@sizeOf(Args) != 0) @ptrCast(&args) else null,
        @sizeOf(Args),
        &out,
    );
    return switch (status) {
        .ok => .fromInt(out),
        .too_many_jobs => error.TooManyJobs,
        .too_many_edges => error.TooManyEdges,
        else => unreachable,
    };
}

// -------------------------------------------------------------------------
// Asking and waiting
// -------------------------------------------------------------------------

/// Has this job finished? True for `Handle.none` and for any handle whose
/// slot has moved on since.
pub fn isDone(self: *Jobs, handle: Handle) bool {
    return native.fx_jobs_is_done(self.core, handle.toInt()) != 0;
}

/// How many jobs are spawned and not yet finished.
pub fn pending(self: *Jobs) u32 {
    return native.fx_jobs_pending(self.core);
}

/// Block until `handle` is done, running other jobs meanwhile.
///
/// With no workers this is where jobs run at all. A job that waits on itself
/// - from inside its own function - is a deadlock on any scheduler, and is
/// caught as one here.
pub fn wait(self: *Jobs, handle: Handle) void {
    switch (native.fx_jobs_wait(self.core, handle.toInt())) {
        .ok => {},
        else => @panic("fluxion-jobs: waiting on a job that can never run - a job waiting on itself, or on one whose dependency waits on it"),
    }
}

/// Block until every job spawned so far is done, running them meanwhile.
pub fn waitAll(self: *Jobs) void {
    switch (native.fx_jobs_wait_all(self.core)) {
        .ok => {},
        else => @panic("fluxion-jobs: jobs are pending but none can run - a dependency cycle"),
    }
}

/// Run one ready job on this thread, if there is one. True if one ran.
///
/// The browser's verb: a frame callback calls `runUpTo` or this, and hands
/// the rest of the frame back to the page.
pub fn runOne(self: *Jobs) bool {
    return native.fx_jobs_run_one(self.core) != 0;
}

/// Run up to `limit` ready jobs on this thread. Returns how many ran.
pub fn runUpTo(self: *Jobs, limit: usize) usize {
    return native.fx_jobs_run_up_to(self.core, limit);
}

// -------------------------------------------------------------------------
// Underneath
// -------------------------------------------------------------------------

fn allocate(context: ?*anyopaque, size: usize, alignment: usize) callconv(.c) ?*anyopaque {
    const gpa: *const Allocator = @ptrCast(@alignCast(context.?));
    return gpa.rawAlloc(size, .fromByteUnits(alignment), @returnAddress());
}

fn release(context: ?*anyopaque, memory: ?*anyopaque, size: usize, alignment: usize) callconv(.c) void {
    const gpa: *const Allocator = @ptrCast(@alignCast(context.?));
    const bytes: [*]u8 = @ptrCast(memory orelse return);
    gpa.rawFree(bytes[0..size], .fromByteUnits(alignment), @returnAddress());
}
