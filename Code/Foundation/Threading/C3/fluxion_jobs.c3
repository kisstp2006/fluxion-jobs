// SPDX-License-Identifier: BSL-1.0
<*
 Fluxion Jobs for C3: a job scheduler with dependencies, through its C core
 (../fluxion_jobs.h). Link the static library (`zig build native` ->
 zig-out/lib/fluxion_jobs_static.lib or libfluxion_jobs_static.a) or the
 shared one.

 A job is a function and up to `jobs::PAYLOAD_SIZE` bytes of arguments, which
 are copied into the scheduler; it may wait on other jobs before it starts:

 ```c3
 import fluxion::foundation::jobs;

 jobs::Jobs js = jobs::create()!;
 defer js.destroy();

 Sum s = { &total, 5 };
 jobs::Handle a = js.spawn(&add, s)!;
 jobs::Handle b = js.spawn_after({ a }, &add, s)!;
 js.wait(b)!;
 js.for_each(items.len, 256, &scale, &items);
 ```

 Every fallible function returns an Optional whose excuse names what the C
 core said: `jobs::TOO_MANY_JOBS`, `jobs::DEADLOCK` and the rest.
*>
module fluxion::foundation::jobs;

// ------------------------------------------------------------------- C ABI

const uint ABI_VERSION = 1;
<* The most bytes of arguments a job may have. *>
const usz PAYLOAD_SIZE = 64;
<* The alignment the arguments have once copied. *>
const usz PAYLOAD_ALIGN = 64;
<* `Options.workers`: one fewer than the CPUs. *>
const uint WORKERS_AUTO = 0xffffffff;
<* `Options.flags`: threads other than the workers may use the scheduler at once. *>
const uint THREAD_SAFE = 1;

<* A job, from spawn until it finishes, and done for ever after. *>
alias Handle = ulong;
<* No job; always done. *>
const Handle NONE = 0;

alias JobFn = fn void(void* payload);
alias RangeFn = fn void(void* context, usz begin, usz end);
alias AllocFn = fn void*(void* context, usz size, usz alignment);
alias FreeFn = fn void(void* context, void* memory, usz size, usz alignment);

struct CAllocator
{
	AllocFn alloc;
	FreeFn free;
	void* context;
}

<* fx_jobs_options. Start from `jobs::default_options()`. *>
struct Options
{
	<* Worker threads, `WORKERS_AUTO`, or 0: the caller runs the jobs. *>
	uint workers;
	<* The most jobs unfinished at once. *>
	uint capacity;
	<* The most unresolved dependency edges at once. *>
	uint edges;
	<* `THREAD_SAFE`, or 0 for the single-threaded scheduler (no workers). *>
	uint flags;
	<* How long an idle thread spins before it sleeps. *>
	uint spin_us;
	uint reserved;
	<* Worker stack size; 0 for the core's default. *>
	usz stack_size;
	<* Set by `create` from its Allocator; leave it alone. *>
	CAllocator allocator;
}

typedef CJobs = void;

extern fn void fx_jobs_options_init(Options* options);
extern fn uint fx_jobs_abi_version();
extern fn CInt fx_jobs_threads_available();
extern fn uint fx_jobs_cpu_count();
extern fn CInt fx_jobs_create(Options* options, CJobs** out);
extern fn void fx_jobs_destroy(CJobs* jobs);
extern fn uint fx_jobs_worker_count(CJobs* jobs);
extern fn CInt fx_jobs_spawn(CJobs* jobs, JobFn fn_, void* payload, usz size, Handle* out);
extern fn CInt fx_jobs_spawn_after(CJobs* jobs, Handle* after, usz after_count, JobFn fn_, void* payload, usz size, Handle* out);
extern fn CInt fx_jobs_is_done(CJobs* jobs, Handle handle);
extern fn uint fx_jobs_pending(CJobs* jobs);
extern fn CInt fx_jobs_wait(CJobs* jobs, Handle handle);
extern fn CInt fx_jobs_wait_all(CJobs* jobs);
extern fn CInt fx_jobs_run_one(CJobs* jobs);
extern fn usz fx_jobs_run_up_to(CJobs* jobs, usz limit);
extern fn void fx_jobs_for_each(CJobs* jobs, usz count, usz chunk, RangeFn fn_, void* context);

// ------------------------------------------------------------------ status

excuse
{
	TOO_MANY_JOBS,
	TOO_MANY_EDGES,
	OUT_OF_MEMORY,
	DEADLOCK,
	INVALID_ARGUMENT,
	ABI_MISMATCH,
}

<*
 The excuse for a non-zero fx_jobs_status.
*>
fn fault status_fault(CInt status)
{
	switch (status)
	{
		case 1: return TOO_MANY_JOBS;
		case 2: return TOO_MANY_EDGES;
		case 3: return OUT_OF_MEMORY;
		case 4: return DEADLOCK;
		default: return INVALID_ARGUMENT;
	}
}

macro void? check(CInt status) @local
{
	if (status != 0) return status_fault(status)~;
}

// ------------------------------------------------------------------- C3 API

fn uint abi_version() => fx_jobs_abi_version();
<* Whether worker threads can run here (not on wasm without threads). *>
fn bool threads_available() => fx_jobs_threads_available() != 0;
<* The CPUs the process may run on. *>
fn uint cpu_count() => fx_jobs_cpu_count();

<* The core's defaults: auto workers, 4096 jobs, 8192 edges, thread-safe, 50 us spin. *>
fn Options default_options()
{
	Options o;
	fx_jobs_options_init(&o);
	return o;
}

<*
 A scheduler. Make one with `create`, end it with `destroy`; copies share it.
*>
struct Jobs
{
	CJobs* core;
	Allocator* allocator;
}

fn void* allocate(void* context, usz size, usz alignment) @local
{
	Allocator a = *(Allocator*)context;
	return alloc::malloc_aligned(a, (sz)size, (sz)alignment) ?? null;
}

fn void release(void* context, void* memory, usz size, usz alignment) @local
{
	Allocator a = *(Allocator*)context;
	alloc::free_aligned(a, memory);
}

<*
 Makes a scheduler whose memory comes from `allocator`. The workers start
 with the first job.

 @return? TOO_MANY_JOBS, OUT_OF_MEMORY, INVALID_ARGUMENT, ABI_MISMATCH
*>
fn Jobs? create(Options options = default_options(), Allocator allocator = mem)
{
	if (fx_jobs_abi_version() != ABI_VERSION) return ABI_MISMATCH~;
	Allocator* box = alloc::new(allocator, Allocator, allocator);
	options.allocator = { &allocate, &release, box };
	CJobs* core;
	CInt status = fx_jobs_create(&options, &core);
	if (status != 0)
	{
		alloc::free(allocator, box);
		return status_fault(status)~;
	}
	return { core, box };
}

<*
 Waits for every job, stops the workers and frees the scheduler.
*>
fn void Jobs.destroy(&self)
{
	if (!self.core) return;
	fx_jobs_destroy(self.core);
	Allocator a = *self.allocator;
	alloc::free(a, self.allocator);
	*self = {};
}

<* Worker threads; the caller's threads are not among them. *>
fn uint Jobs.worker_count(&self) => fx_jobs_worker_count(self.core);
<* Jobs spawned and not yet finished. *>
fn uint Jobs.pending(&self) => fx_jobs_pending(self.core);
<* Whether the job has finished; `NONE` always has. *>
fn bool Jobs.is_done(&self, Handle handle) => fx_jobs_is_done(self.core, handle) != 0;

<*
 Runs `func(payload)` as a job, with a copy of `size` bytes at `payload`.

 @return? TOO_MANY_JOBS, INVALID_ARGUMENT : "INVALID_ARGUMENT for a size over PAYLOAD_SIZE"
*>
fn Handle? Jobs.spawn_raw(&self, JobFn func, void* payload, usz size)
{
	Handle h;
	check(fx_jobs_spawn(self.core, func, payload, size, &h))!;
	return h;
}

<*
 Runs `func(payload)` once every job in `after` has finished.

 @return? TOO_MANY_JOBS, TOO_MANY_EDGES, INVALID_ARGUMENT
*>
fn Handle? Jobs.spawn_after_raw(&self, Handle[] after, JobFn func, void* payload, usz size)
{
	Handle h;
	check(fx_jobs_spawn_after(self.core, after.ptr, after.len, func, payload, size, &h))!;
	return h;
}

<*
 Runs `func(&copy)` as a job, `copy` a copy of `args`; `func` is a
 `fn void(Args*)` for the type of `args`.

 @require $Typeof(args)::size <= PAYLOAD_SIZE : "Arguments over PAYLOAD_SIZE bytes: pass a pointer"
*>
macro Handle? Jobs.spawn(&self, func, args)
{
	var copy = args;
	return self.spawn_raw((JobFn)func, &copy, $Typeof(args)::size);
}

<*
 Runs `func(&copy)` once every job in `after` has finished.

 @require $Typeof(args)::size <= PAYLOAD_SIZE : "Arguments over PAYLOAD_SIZE bytes: pass a pointer"
*>
macro Handle? Jobs.spawn_after(&self, Handle[] after, func, args)
{
	var copy = args;
	return self.spawn_after_raw(after, (JobFn)func, &copy, $Typeof(args)::size);
}

<*
 Waits for the job to finish, running jobs meanwhile.

 @return? DEADLOCK : "Nothing could ever finish it: no workers, not thread-safe, nothing ready"
*>
fn void? Jobs.wait(&self, Handle handle) => check(fx_jobs_wait(self.core, handle));

<*
 Waits for every job spawned so far, running jobs meanwhile.

 @return? DEADLOCK
*>
fn void? Jobs.wait_all(&self) => check(fx_jobs_wait_all(self.core));

<* Runs one ready job on this thread, if there is one. *>
fn bool Jobs.run_one(&self) => fx_jobs_run_one(self.core) != 0;
<* Runs up to `limit` ready jobs on this thread; returns how many ran. *>
fn usz Jobs.run_up_to(&self, usz limit) => fx_jobs_run_up_to(self.core, limit);

<*
 Calls `func(context, begin, end)` over [0, count) in chunks of at most
 `chunk`, spread over the workers and this thread, and returns when every
 chunk has run. It cannot fail: where there is no room for helpers it runs
 the chunks itself.
*>
fn void Jobs.for_each_raw(&self, usz count, usz chunk, RangeFn func, void* context)
{
	fx_jobs_for_each(self.core, count, chunk, func, context);
}

<*
 `for_each_raw` with a typed context: `func` is a `fn void(Ctx*, usz, usz)`.

*>
macro void Jobs.for_each(&self, usz count, usz chunk, func, context)
{
	self.for_each_raw(count, chunk, (RangeFn)func, (void*)context);
}
