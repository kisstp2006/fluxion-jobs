// SPDX-License-Identifier: BSL-1.0

//! The C core's API, as `Code/Foundation/Threading/fluxion_jobs.h` declares
//! it. The Zig API in `Jobs.zig` and `parallel.zig` is over this.

pub const abi_version = 1;
pub const payload_size = 64;
pub const payload_align = 64;
pub const workers_auto: u32 = 0xffff_ffff;
pub const thread_safe: u32 = 1;

pub const Status = enum(c_int) {
    ok = 0,
    too_many_jobs = 1,
    too_many_edges = 2,
    out_of_memory = 3,
    deadlock = 4,
    invalid_argument = 5,
    _,
};

pub const Handle = u64;
pub const Fn = *const fn (payload: ?*anyopaque) callconv(.c) void;
pub const RangeFn = *const fn (context: ?*anyopaque, begin: usize, end: usize) callconv(.c) void;

pub const Allocator = extern struct {
    alloc: ?*const fn (context: ?*anyopaque, size: usize, alignment: usize) callconv(.c) ?*anyopaque,
    free: ?*const fn (context: ?*anyopaque, memory: ?*anyopaque, size: usize, alignment: usize) callconv(.c) void,
    context: ?*anyopaque,
};

pub const Options = extern struct {
    workers: u32,
    capacity: u32,
    edges: u32,
    flags: u32,
    spin_us: u32,
    reserved: u32,
    stack_size: usize,
    allocator: Allocator,
};

pub const Core = opaque {};

pub extern fn fx_jobs_abi_version() u32;
pub extern fn fx_jobs_threads_available() c_int;
pub extern fn fx_jobs_cpu_count() u32;
pub extern fn fx_jobs_options_init(options: *Options) void;
pub extern fn fx_jobs_create(options: *const Options, out: *?*Core) Status;
pub extern fn fx_jobs_destroy(jobs: ?*Core) void;
pub extern fn fx_jobs_worker_count(jobs: *const Core) u32;
pub extern fn fx_jobs_spawn(jobs: *Core, function: Fn, payload: ?*const anyopaque, size: usize, out: ?*Handle) Status;
pub extern fn fx_jobs_spawn_after(jobs: *Core, after: ?[*]const Handle, after_count: usize, function: Fn, payload: ?*const anyopaque, size: usize, out: ?*Handle) Status;
pub extern fn fx_jobs_is_done(jobs: *const Core, handle: Handle) c_int;
pub extern fn fx_jobs_pending(jobs: *const Core) u32;
pub extern fn fx_jobs_wait(jobs: *Core, handle: Handle) Status;
pub extern fn fx_jobs_wait_all(jobs: *Core) Status;
pub extern fn fx_jobs_run_one(jobs: *Core) c_int;
pub extern fn fx_jobs_run_up_to(jobs: *Core, limit: usize) usize;
pub extern fn fx_jobs_for_each(jobs: *Core, count: usize, chunk: usize, function: RangeFn, context: ?*anyopaque) void;
