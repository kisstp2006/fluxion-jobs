// SPDX-License-Identifier: BSL-1.0

//! Fork and join, over a range.
//!
//! ```zig
//! parallel.forEach(&jobs, particles.len, 256, &particles, step);
//! // every particle has been stepped when this returns
//! ```
//!
//! The loop everyone writes by hand - cut a range into chunks, spawn a job
//! per chunk, wait for them all - done once, properly: as many helper jobs
//! as there are workers to run them, each taking the next chunk until there
//! are none, and the calling thread taking chunks with them. With no
//! workers, or a single chunk, the chunks run on the calling thread, in
//! order, with nothing spawned: a browser build takes the same code and
//! spends the same frame on it - just alone.

const std = @import("std");
const Jobs = @import("Jobs.zig");
const native = @import("native.zig");

/// Call `function(context, begin, end)` for consecutive chunks of `[0, count)`
/// at most `chunk` long, in parallel, and return when all have run.
///
/// `chunk` is the grain: small enough that the work spreads across the
/// workers, large enough that taking a chunk is not most of it. A few
/// hundred particles, a row of pixels, a thousand entities.
///
/// Never fails today: a scheduler with no slot free for a helper has the
/// caller do the work itself. The error set stays so that callers do not
/// have to change if that ever stops being true.
pub fn forEach(
    jobs: *Jobs,
    count: usize,
    chunk: usize,
    context: anytype,
    comptime function: fn (@TypeOf(context), usize, usize) void,
) Jobs.Error!void {
    if (count == 0) return;
    const Context = @TypeOf(context);
    const Shim = struct {
        fn run(ctx: ?*anyopaque, begin: usize, end: usize) callconv(.c) void {
            const c: *const Context = @ptrCast(@alignCast(ctx.?));
            function(c.*, begin, end);
        }
    };
    var copy = context;
    native.fx_jobs_for_each(jobs.core, count, chunk, Shim.run, @ptrCast(&copy));
}

/// `forEach` over a slice, with the chunk handed over as a slice.
pub fn forSlice(
    jobs: *Jobs,
    comptime T: type,
    items: []T,
    chunk: usize,
    comptime function: fn ([]T) void,
) Jobs.Error!void {
    const Shim = struct {
        fn run(all: []T, begin: usize, stop: usize) void {
            function(all[begin..stop]);
        }
    };
    return forEach(jobs, items.len, chunk, items, Shim.run);
}
