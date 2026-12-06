/* SPDX-License-Identifier: BSL-1.0 */
#ifndef FLUXION_JOBS_H
#define FLUXION_JOBS_H

/* Fluxion Jobs - work, handed out and waited for.
 *
 * C11, one translation unit (Implementation/fluxion_jobs.c). Nothing global: every
 * piece of state lives in the scheduler the caller made, and the memory for
 * it comes from the caller's allocator (or the C library's, if none is given
 * and there is one).
 *
 *     fxj_options options;
 *     fxj_options_init(&options);              // a worker per spare core
 *     fxj_jobs *jobs;
 *     if (fxj_create(&options, &jobs) != FXJ_OK) ...;
 *
 *     fxj_handle a, b, m;
 *     fxj_spawn(jobs, decode, &albedo, sizeof albedo, &a);
 *     fxj_spawn(jobs, decode, &normal, sizeof normal, &b);
 *     fxj_handle deps[2] = { a, b };
 *     fxj_spawn_after(jobs, deps, 2, assemble, &material, sizeof material, &m);
 *     fxj_wait(jobs, m);
 *
 *     fxj_destroy(jobs);                        // finishes what is left first
 *
 * A job is a function and up to FXJ_PAYLOAD_SIZE bytes, copied into a slot
 * when it is spawned: the function gets a pointer to that copy. Spawning
 * allocates nothing; a full scheduler says FXJ_TOO_MANY_JOBS instead.
 *
 * A handle is a 64-bit value (slot index in the low half, generation in the
 * high half) that reads as done for ever once its job has finished, however
 * many times the slot is reused. Zero is "no job", and is always done.
 *
 * Waiting helps: a thread that waits runs ready jobs while it does, which is
 * how a scheduler with no workers runs anything at all. That is the browser
 * mode (and every build without threads): no workers, no locks, and the
 * jobs run on the thread that waits for them or calls fxj_run_one.
 *
 * Thread-safety: with workers, or with FXJ_THREAD_SAFE, every function but
 * fxj_create and fxj_destroy may be called from any thread at once. Without
 * either the scheduler belongs to one thread. */

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32) && defined(FX_JOBS_SHARED)
# if defined(FX_JOBS_BUILD)
#  define FX_JOBS_API __declspec(dllexport)
# else
#  define FX_JOBS_API __declspec(dllimport)
# endif
#elif defined(__GNUC__)
# define FX_JOBS_API __attribute__((visibility("default")))
#else
# define FX_JOBS_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define FXJ_ABI_VERSION 1

/* The most bytes a job's payload may have. Pass a pointer to anything bigger. */
#define FXJ_PAYLOAD_SIZE 64
/* The alignment the payload copy has inside its slot. */
#define FXJ_PAYLOAD_ALIGN 64

/* The numbers are part of the ABI: new ones are added at the end. */
typedef enum fxj_status {
    FXJ_OK = 0,
    FXJ_TOO_MANY_JOBS = 1,     /* every slot is taken: wait for some, or ask for more capacity */
    FXJ_TOO_MANY_EDGES = 2,    /* every dependency edge is taken */
    FXJ_OUT_OF_MEMORY = 3,     /* fxj_create's allocation failed */
    FXJ_DEADLOCK = 4,          /* a wait that nothing can ever end: no workers, nothing to run */
    FXJ_INVALID_ARGUMENT = 5   /* a NULL that may not be, a payload over FXJ_PAYLOAD_SIZE */
} fxj_status;

/* A job, from spawn until it finishes, and done for ever after. */
typedef uint64_t fxj_handle;
#define FXJ_HANDLE_NONE ((fxj_handle)0)
#define FXJ_HANDLE_INDEX(h) ((uint32_t)((h) & 0xffffffffu))
#define FXJ_HANDLE_GENERATION(h) ((uint32_t)((h) >> 32))

/* What a job runs: `payload` points at the job's own copy of what was
 * spawned with it, FXJ_PAYLOAD_ALIGN-aligned, valid until the function
 * returns. */
typedef void (*fxj_fn)(void *payload);

/* What fxj_for_each runs: one chunk, [begin, end). */
typedef void (*fxj_range_fn)(void *context, size_t begin, size_t end);

/* Where the scheduler's memory comes from. fxj_create makes every
 * allocation the scheduler will ever make, and fxj_destroy gives it back
 * with the same size and alignment. `alloc` returns NULL for "no". */
typedef struct fxj_allocator {
    void *(*alloc)(void *context, size_t size, size_t alignment);
    void (*free)(void *context, void *memory, size_t size, size_t alignment);
    void *context;
} fxj_allocator;

/* fxj_options.workers: one fewer than the machine has cores. */
#define FXJ_WORKERS_AUTO 0xffffffffu

/* fxj_options.flags */
/* Callers on more than one thread, even with no workers. Implied by any
 * workers; without it and without workers there are no locks at all. */
#define FXJ_THREAD_SAFE 1u

typedef struct fxj_options {
    /* Worker threads, started the first time a job is spawned. 0 means the
     * callers run everything; FXJ_WORKERS_AUTO one per spare core. Always 0
     * where the build has no threads. */
    uint32_t workers;
    /* How many jobs may be in flight (spawned and not finished) at once. */
    uint32_t capacity;
    /* How many dependency edges may be in flight: a job after three others
     * is three edges, until each of the three finishes. */
    uint32_t edges;
    uint32_t flags;
    /* About how long, in microseconds, an idle worker or a waiting thread
     * spins looking for work before it sleeps. */
    uint32_t spin_us;
    uint32_t reserved;
    /* Each worker's stack, in bytes; 0 for 16 MiB. Reserved, not committed,
     * where the platform can tell the difference. */
    size_t stack_size;
    /* alloc == NULL: the C library's, where the build has one. */
    fxj_allocator allocator;
} fxj_options;

/* The defaults: FXJ_WORKERS_AUTO, 4096 jobs, 8192 edges, thread-safe, the
 * C library's allocator. */
FX_JOBS_API void fxj_options_init(fxj_options *options);

typedef struct fxj_jobs fxj_jobs;

FX_JOBS_API uint32_t fxj_abi_version(void);
/* Whether this build can run worker threads at all. */
FX_JOBS_API int fxj_threads_available(void);
/* Logical processors, at least 1. */
FX_JOBS_API uint32_t fxj_cpu_count(void);

/* Make a scheduler. Its workers start with the first spawn. */
FX_JOBS_API fxj_status fxj_create(const fxj_options *options, fxj_jobs **out);
/* Run every job still in flight, stop the workers, give the memory back.
 * Nothing else may be using the scheduler. NULL is fine. */
FX_JOBS_API void fxj_destroy(fxj_jobs *jobs);

/* How many workers there are, or will be once the first job is spawned. */
FX_JOBS_API uint32_t fxj_worker_count(const fxj_jobs *jobs);

/* Run fn(copy of payload) on some thread, some time from now. `size` bytes
 * of `payload` are copied (at most FXJ_PAYLOAD_SIZE; 0 and NULL is fine). */
FX_JOBS_API fxj_status fxj_spawn(fxj_jobs *jobs, fxj_fn fn, const void *payload, size_t size, fxj_handle *out);
/* Like fxj_spawn, but the job does not start until every job in `after`
 * has finished. Handles to jobs already done, and FXJ_HANDLE_NONE, cost
 * nothing. On failure nothing was spawned and no edge is held. */
FX_JOBS_API fxj_status fxj_spawn_after(fxj_jobs *jobs, const fxj_handle *after, size_t after_count, fxj_fn fn,
                                   const void *payload, size_t size, fxj_handle *out);

/* Has this job finished? True of FXJ_HANDLE_NONE. */
FX_JOBS_API int fxj_is_done(const fxj_jobs *jobs, fxj_handle handle);
/* Jobs spawned and not yet finished. */
FX_JOBS_API uint32_t fxj_pending(const fxj_jobs *jobs);

/* Block until `handle` is done, running other jobs meanwhile.
 * FXJ_DEADLOCK where nothing could ever finish it: no other thread may run
 * jobs and there is nothing ready here - a job waiting on itself. */
FX_JOBS_API fxj_status fxj_wait(fxj_jobs *jobs, fxj_handle handle);
/* Block until every job spawned so far is done, running them meanwhile.
 * FXJ_DEADLOCK on a dependency cycle with no other thread to blame. */
FX_JOBS_API fxj_status fxj_wait_all(fxj_jobs *jobs);

/* Run one ready job on this thread, if there is one: 1 if one ran. */
FX_JOBS_API int fxj_run_one(fxj_jobs *jobs);
/* Run up to `limit` ready jobs on this thread; how many ran. */
FX_JOBS_API size_t fxj_run_up_to(fxj_jobs *jobs, size_t limit);

/* fn(context, begin, end) for consecutive chunks of [0, count) at most
 * `chunk` long (0 counts as 1), in parallel, returning when all have run.
 * The calling thread runs chunks too. With no workers, or one chunk, they
 * all run here, in order. Never fails: with no slot free for a helper the
 * caller does the work itself. */
FX_JOBS_API void fxj_for_each(fxj_jobs *jobs, size_t count, size_t chunk, fxj_range_fn fn, void *context);

#ifdef __cplusplus
}
#endif

#endif /* FLUXION_JOBS_H */
