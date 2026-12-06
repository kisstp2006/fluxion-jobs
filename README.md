# Fluxion Jobs

Work, handed out and waited for, on every core the machine has or on none at
all, which is the browser. A C core, with APIs for Zig 0.17, C# (.NET 10) and
C3.

| Module | What it is |
| --- | --- |
| `Jobs` | The scheduler: `spawn`, `spawnAfter`, `wait`, `waitAll`, `runUpTo`. |
| `parallel` | Fork and join over a range or a slice, on top of it. |

```zig
const jobs_lib = @import("fluxion_jobs");

var jobs: jobs_lib.Jobs = try .init(gpa, .{ .io = io });
defer jobs.deinit();

const a = try jobs.spawn(decode, .{&albedo});
const b = try jobs.spawn(decode, .{&normal});
const m = try jobs.spawnAfter(&.{ a, b }, assemble, .{&material});
jobs.wait(m);

try jobs_lib.parallel.forSlice(&jobs, Particle, particles, 256, step);
```

**A job is a function and its arguments, copied into a slot.** Spawning
allocates nothing: the arguments go into a 64-byte payload in the slot (each
slot is two cache lines, the payload one of them), the slot goes onto the
ready queue, and a worker takes it from there. Anything
bigger than the payload is passed by pointer. Past `capacity` jobs in flight,
`spawn` says `error.TooManyJobs` rather than reaching for the heap in the
middle of a frame.

**A handle stays valid after the job is done, and says so.** Slots are reused,
but a slot's generation steps every time its job finishes, so a handle to a
finished job is never mistaken for whatever took the slot after it. A handle
is a [Fluxion Id](https://github.com/kisstp2006/fluxion-id) handle, eight
bytes, `none` for "nothing to wait on".

**Waiting helps.** A thread waiting for a job runs whatever is ready instead
of sleeping while the queue is not empty, so a frame that waits on its own
jobs never leaves a core idle - and so the whole thing works with no workers.
An idle thread spins for a moment (50 us by default) before it sleeps, and is
woken only for what concerns it: a worker when there is work, a waiter when
the job it waits on finishes.

**Workers take work in bunches.** An idle worker looks at the queue about
once a microsecond rather than as fast as it can - every look is a cache line
taken from the thread filling it - and takes what has piled up, up to
sixteen jobs, into an inbox of its own that any other idle thread may take
from. The slots of finished jobs go back sixteen at a time too, onto a stack
of the worker's that a spawner short of slots takes whole, so `TooManyJobs`
still means every slot is in use.

**Dependencies are edges, not callbacks.** `spawnAfter` counts the
dependencies that have not finished and hangs an edge on each; when one
finishes, it walks its edges and releases whatever they lead to. A dependency
already done is skipped at spawn time and costs nothing. A cycle can only be
made by waiting on a job from inside itself, and that is caught as the
deadlock it is. A job whose finish releases another runs that one next on the
same thread, without a trip through the queue.

**`forEach` splits the range once.** The caller and up to one helper job per
worker claim chunks from a shared counter until it runs out; the helpers are
spawned as one batch, and a helper that finds nothing left returns at once.

## The browser, by itself

```bash
zig build web          # zig-out/web/index.html and the .wasm beside it
```

The same source compiled for `wasm32-freestanding`. There is no `Io` there, so
there are no worker threads, and `Jobs.init` needs telling nothing: it sees
that threads are not available on the target and has zero. The page's frame
callback calls `runUpTo(budget)` - a few jobs, then the frame is handed back -
and the tiles of a Mandelbrot set arrive over a couple of seconds at four jobs
a frame, or in one at sixty-four.

`Jobs.threads_available` is the compile-time fact behind it: false for a wasm
module without shared memory, for `-fsingle-threaded` builds, and for
freestanding targets. On a target that has threads but was given no `Io`, the
answer is the same zero, because an `Io` is what a worker parks on. Nothing in
the API changes between the two: `spawn`, `wait` and `spawnAfter` do what they
say on both, and the native demo renders the same picture both ways to prove
it.

Native, for comparison, on the machine this was written on:

| | 512x512 in 32x32 tiles |
| --- | --- |
| 7 workers | 18 ms |
| 0 workers | 106 ms |

## What it is not

One shared queue - lock-free, bounded, a slot's index per cell - and the
workers' inboxes, but no per-worker deques that spawns go to: those need to
know which thread is spawning, which a C core called from any thread, any
language and no thread at all cannot know cheaply. The continuation above
takes most of what they would give a dependency chain. The API does not care
which is underneath.

No priorities, no affinities. A job that needs to run on the main thread - a
GL call - is a job the main thread runs with `runOne` from a queue of its own,
which is what `.io = null` on a second scheduler gives you.

## From C, from C#, and from C3

The scheduler is the C core's work: `Code/Foundation/Threading/fluxion_jobs.h` and
`Code/Foundation/Threading/Implementation/fluxion_jobs.c`, C11, one translation unit, with Win32 threads on
Windows, pthreads elsewhere, and nothing at all on wasm. It has no globals:
everything is in the `fx_jobs_jobs` that `fx_jobs_create` makes, from the allocator
the caller gives it (malloc where it gives none), in one block. The Zig API
is a thin layer over it.

```c
fx_jobs_options o;
fx_jobs_options_init(&o);              /* auto workers, 4096 jobs, 8192 edges */
fx_jobs_jobs *jobs;
if (fx_jobs_create(&o, &jobs) != FX_JOBS_OK) return;

struct decode_args args = {&albedo};
fx_jobs_handle a, b;
fx_jobs_spawn(jobs, decode, &args, sizeof args, &a);         /* args copied */
fx_jobs_spawn_after(jobs, &a, 1, assemble, &args, sizeof args, &b);
fx_jobs_wait(jobs, b);
fx_jobs_for_each(jobs, count, 256, step, particles);     /* (ctx, begin, end) */
fx_jobs_destroy(jobs);                                   /* waits for the rest */
```

Every call that can fail answers with an `fx_jobs_status`. `workers = 0` with
`flags = 0` is the single-threaded scheduler: no atomics, no locks, and the
caller runs everything with `fx_jobs_wait`, `fx_jobs_wait_all` or `fx_jobs_run_up_to`;
there, a wait that nothing can end is `FX_JOBS_DEADLOCK` instead of a hang.

`zig build native` builds it as a shared library (`fluxion_jobs.dll`,
`libfluxion_jobs.so`, `.dylib`) and a static one (`fluxion_jobs_static`), with
the header. The C# binding in `Code/Foundation/Threading/Managed/Fluxion.Jobs` loads the shared one:

```csharp
using Fluxion.Jobs;

using var jobs = new JobScheduler();                  // or new() { Workers = 0 }
JobHandle a = jobs.Spawn(() => Decode(albedo));
JobHandle b = jobs.Spawn(() => Assemble(material), a);
jobs.Wait(b);
jobs.ForEach(particles.Length, 256, (begin, end) => Step(particles, begin, end));

// No allocation, no GC handle: an unmanaged function and up to 64 bytes.
jobs.Spawn(&Native.Step, new StepArgs { Particles = p, Count = n });
```

A job that throws does not take the scheduler down: its exception comes out
of the next `Wait` or `WaitAll` as an `AggregateException`. A failed call
throws `JobException`, whose `Status` is the core's.

The C3 module is `Code/Foundation/Threading/C3/fluxion_jobs.c3`,
`module fluxion::foundation::jobs`, linked against
the static library; its memory comes from a C3 `Allocator` (`mem` unless
told), and a status comes back as a fault:

```c3
jobs::Jobs js = jobs::create()!;
defer js.destroy();

jobs::Handle a = js.spawn(&decode, (Decode){ &albedo })!;   // fn void(Decode*)
jobs::Handle b = js.spawn_after({ a }, &assemble, (Assemble){ &material })!;
js.wait(b)!;
js.for_each(particles.len, 256, &step, &particles);  // fn void(Particle[]*, usz, usz)
```

## Layout

| Where | What |
| --- | --- |
| `Code/Foundation/Threading/` | The public C header (`fluxion_jobs.h`). |
| `Code/Foundation/Threading/Implementation/` | The C core. |
| `Code/Foundation/Threading/C3/` | The C3 module. |
| `Code/Foundation/Threading/Managed/` | The C# binding (`Fluxion.Jobs`). |
| `UnitTests/FoundationTest/Threading/` | The C, C3 and C# tests. |
| `src/` | The Zig API over the C core, and its tests. |
| `Tools/Bench/` | The benchmark (`zig build bench`). |
| `Data/Samples/` | The examples. |

## Install

```bash
zig fetch --save git+https://github.com/kisstp2006/fluxion-jobs
```

Or, for a checkout next to your project, add to `build.zig.zon`:

```zig
.dependencies = .{
    .fluxion_jobs = .{ .path = "../fluxion-jobs" },
},
```

Either way, wire it up in `build.zig`:

```zig
const fluxion = b.dependency("fluxion_jobs", .{
    .target = target,
    .optimize = optimize,
});
exe_mod.addImport("fluxion_jobs", fluxion.module("fluxion_jobs"));
```

```zig
const jobs_lib = @import("fluxion_jobs");
```

One dependency comes with it, fetched the same way and needing nothing from
you: [Fluxion Id](https://github.com/kisstp2006/fluxion-id), whose
generational handle is what a job is known by.

## Where it sits

The second tier of the Fluxion licence ladder: `BSL-1.0`, built on one
tier-one library. Engine infrastructure, like `fluxion-mem`, and asking
nothing of a binary built from it.

## The tests

Every Zig test runs twice: once with an `Io` and as many workers as the machine
gives, once with neither. The point is that they pass the same way - the order
jobs run in may differ, what they did may not. A thousand jobs each running
once, a chain of two hundred dependencies in order, a handle that outlives its
slot several times over, every slot taken and every edge taken, a job spawning
a job, and a range of ten thousand covered exactly once. The browser build is
part of `zig build test`, so a change that breaks the no-thread path fails
here and not in a browser later.

The C API has its own suite, from C
(`UnitTests/FoundationTest/Threading/native_c.c`, also part of `zig build
test`): every mode - single-threaded, thread-safe without workers, one,
two and many workers, with and without spinning - and the stress loops, which
run random dependency graphs from four spawning threads checking that nothing
starts before what it waits on, nested spawns and `forEach` from inside jobs,
many threads waiting on the same jobs, schedulers made and destroyed while
busy, and one slot reused as fast as it is given back. `zig build stress --
300` runs them optimised for as many rounds as asked; they also pass under
ThreadSanitizer (Linux). `zig build test-managed` runs the C# binding against
the shared library, and `zig build test-c3` the C3 module.

## Build

```bash
zig build test          # the Zig and C suites, and the wasm build
zig build test-native   # the C API, from C (the stress loops included)
zig build stress -- 300 # the stress loops alone, optimised, 300 rounds
zig build test-managed  # the C# binding, against the shared library (needs the .NET 10 SDK)
zig build test-c3 -Dc3c=path/to/c3c   # the C3 module
zig build native        # the shared and static libraries, and the header
zig build example       # tiles with every core and with none, and a graph
zig build web           # the browser example into zig-out/web
zig build bench         # timings; -- --out jobs.json writes them as fluxion-bench-v1
zig build docs          # generate API docs into zig-out/docs
```

## Licence

`BSL-1.0`. See [LICENSE](LICENSE).
