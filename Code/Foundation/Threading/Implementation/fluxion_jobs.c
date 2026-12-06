/* SPDX-License-Identifier: BSL-1.0 */

/* Fluxion Jobs, the C core. See ../fluxion_jobs.h for the API.
 *
 * How it is put together:
 *
 *   slots   one per job in flight, 128 bytes, 64-aligned: a header line (the
 *           state word, the dependency count, the waiter count, the free-list
 *           link, the function) and a payload line. Free slots are a
 *           lock-free stack (index plus an ABA tag in one 64-bit word).
 *
 *   state   a slot's generation (high 32 bits) and the head of the list of
 *           edges hanging on it (low 32). A dependent attaches an edge with a
 *           compare-and-swap that expects the generation of its handle; the
 *           job finishing swaps in the next generation and an empty list in
 *           one exchange. So an edge is either seen by the finisher or the
 *           attach fails and the dependency counts as done - never neither.
 *
 *   queue   one bounded multi-producer multi-consumer ring of ready slot
 *           indices (Vyukov's, with sequence numbers per cell). It is as long
 *           as there are slots, so it cannot overflow: a producer that
 *           reserves a cell only ever waits for a consumer that has already
 *           claimed the cell's last occupant to finish reading it.
 *
 *   waking  targeted. Idle workers spin for a while, then sleep on one
 *           condition variable; a spawn signals only as many of them as it
 *           made jobs, and only if any are asleep (a counter read after the
 *           queue write, both sequentially consistent, so a sleeper either
 *           sees the job or is counted). A thread waiting on a job marks the
 *           job's slot before it sleeps, and only the finish of a marked
 *           slot wakes waiters; wait-all sleepers are woken only when the
 *           last job finishes.
 *
 *   chains  when a finishing job makes a dependent ready, the finishing
 *           thread runs it next itself (a loop, not recursion), so a chain
 *           of jobs never goes through the queue or wakes anybody.
 *
 *   batches a worker takes its share of the queue at once - up to 16 jobs,
 *           no more than the queue's depth over the threads taking from it -
 *           into an inbox of its own, which any other thread with nothing to
 *           do empties from the other end: every inbox entry is claimed with
 *           an exchange, so a job runs once whoever gets it. A job waiting
 *           on another in the same worker's inbox runs it itself.
 *
 *   hoards  a worker gives finished jobs' slots back sixteen at a time, or
 *           when it runs out of work, onto a stack of its own that a spawner
 *           finding no free slot takes whole: so the free list's head moves
 *           once per sixteen jobs, not once per job, and "no free slot" is
 *           still only said when every slot is in use.
 *
 *   alone   a scheduler with no workers that is not marked thread-safe is
 *           one thread's: every atomic read-modify-write becomes a plain
 *           load and store, there are no locks and no spinning. That is the
 *           browser build, and every build without threads. */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
# define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
# define _DARWIN_C_SOURCE 1
#endif

#include "fluxion_jobs.h"

#include <stdatomic.h>
#include <stdbool.h>

/* ------------------------------------------------------------------------
 * Platform
 * ------------------------------------------------------------------------ */

#if defined(FX_JOBS_NO_THREADS)
#elif defined(_WIN32)
# define FX_JOBS_WIN32 1
#elif defined(__wasm__) && !defined(__EMSCRIPTEN_PTHREADS__)
# define FX_JOBS_NO_THREADS 1
#elif defined(__unix__) || defined(__APPLE__) || defined(__EMSCRIPTEN__)
# define FX_JOBS_POSIX 1
#else
# define FX_JOBS_NO_THREADS 1
#endif

#if !defined(FX_JOBS_NO_LIBC) && defined(__wasm__) && !defined(__EMSCRIPTEN__) && !defined(__wasi__)
# define FX_JOBS_NO_LIBC 1
#endif

#if defined(FX_JOBS_WIN32)
# ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
# endif
# ifndef NOMINMAX
#  define NOMINMAX
# endif
# include <windows.h>
typedef SRWLOCK fx_jobs_lock;
typedef CONDITION_VARIABLE fx_jobs_cond;
typedef HANDLE fx_jobs_thread;
#elif defined(FX_JOBS_POSIX)
# include <pthread.h>
# include <time.h>
# include <unistd.h>
typedef pthread_mutex_t fx_jobs_lock;
typedef pthread_cond_t fx_jobs_cond;
typedef pthread_t fx_jobs_thread;
#else
typedef int fx_jobs_lock;
typedef int fx_jobs_cond;
typedef int fx_jobs_thread;
#endif

#if !defined(FX_JOBS_NO_LIBC)
# include <stdlib.h>
#endif

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
# define fx_jobs_relax() __builtin_ia32_pause()
#elif defined(__aarch64__) || defined(__arm__)
# define fx_jobs_relax() __asm__ __volatile__("yield" ::: "memory")
#else
# define fx_jobs_relax() ((void)0)
#endif

#define END 0xffffffffu

/* Start fetching a slot this thread is about to write. */
#if defined(__GNUC__) || defined(__clang__)
# define prefetch_slot(s) (__builtin_prefetch((s), 1, 3), __builtin_prefetch((s)->payload, 1, 3))
#else
# define prefetch_slot(s) ((void)(s))
#endif
#define CACHE_LINE 64
#define DEFAULT_STACK ((size_t)16 << 20)
#define DEFAULT_SPIN_US 50u
#define MAX_HELPERS 64u
/* Jobs a worker takes from the queue at once, at most. */
#define INBOX 16u
/* Finished jobs' slots a worker keeps before giving them back. */
#define HOARD 16u

/* ------------------------------------------------------------------------
 * The scheduler
 * ------------------------------------------------------------------------ */

typedef struct slot {
    /* generation << 32 | first edge */
    _Atomic uint64_t state;
    /* 1 (the spawner's guard) + dependencies not yet done, while waiting */
    _Atomic uint32_t pending;
    /* threads asleep until this slot's job finishes */
    _Atomic uint32_t waiters;
    /* while free, the next free slot */
    _Atomic uint32_t next_free;
    uint32_t reserved;
    fx_jobs_fn fn;
    _Alignas(FX_JOBS_PAYLOAD_ALIGN) unsigned char payload[FX_JOBS_PAYLOAD_SIZE];
} slot;

_Static_assert(sizeof(slot) == 128, "a slot is two cache lines");

/* "When the job this hangs on finishes, `to` waits for one fewer." */
typedef struct edge {
    _Atomic uint32_t next;
    uint32_t to;
} edge;

typedef struct cell {
    _Atomic uint32_t seq;
    uint32_t value;
} cell;

/* How many jobs a thread has made live, begun finishing and finished. One
 * per worker, written by it alone, and one for every other thread: a job's
 * count changes on the cache line of the thread that touches it rather than
 * on one line every thread fights over. `pending` and `wait_all` add them up. */
typedef struct tally {
    _Atomic uint32_t spawned;
    _Atomic uint32_t started;
    _Atomic uint32_t done;
    /* A worker's: freed slots not yet given back, linked through next_free.
     * Pushed by the worker alone; taken whole by anyone. */
    _Atomic uint32_t hoard;
    struct fx_jobs_jobs *owner;
    /* Pushes since the hoard was last given back (the worker's alone). */
    uint32_t hoard_count;
    /* The worker's number, or END for the tally of everyone else. */
    uint32_t index;
    unsigned char pad[CACHE_LINE - 6 * sizeof(uint32_t) - sizeof(void *)];
} tally;

_Static_assert(sizeof(tally) == CACHE_LINE, "a tally is one cache line");

/* A worker's share of the queue, taken in one go. An entry is a slot index
 * or END; whoever exchanges it for END runs it. */
typedef struct inbox {
    _Atomic uint32_t item[INBOX];
} inbox;

_Static_assert(sizeof(inbox) == CACHE_LINE, "an inbox is one cache line");

struct fx_jobs_jobs {
    slot *slots;
    edge *edges;
    cell *cells;
    fx_jobs_thread *threads;
    /* [0] for threads that are not workers, [1 + k] for worker k */
    tally *tallies;
    /* [k] for worker k */
    inbox *inboxes;
    uint32_t capacity;
    uint32_t edge_count;
    uint32_t mask;
    uint32_t workers_wanted;
    /* Atomics and locks for real: workers, or callers on several threads. */
    bool mt;
    uint32_t spin_us;
    /* The longest pause between two looks of an idle worker: about 1 us. */
    uint32_t poll_pauses;
    size_t stack_size;
    fx_jobs_allocator allocator;
    void *block;
    size_t block_size;
#if defined(FX_JOBS_WIN32)
    uint64_t ticks_per_second;
#endif

    _Alignas(CACHE_LINE) _Atomic uint32_t enq;
    _Alignas(CACHE_LINE) _Atomic uint32_t deq;
    _Alignas(CACHE_LINE) _Atomic uint64_t free_slots;
    _Alignas(CACHE_LINE) _Atomic uint64_t free_edges;
    /* Threads holding free slots that are in no list for a moment: taken
     * from a hoard, on the way to the free list. */
    _Alignas(CACHE_LINE) _Atomic uint32_t movers;
    _Alignas(CACHE_LINE) _Atomic uint32_t sleepers;
    _Atomic uint32_t parked_waiters;
    _Atomic uint32_t all_waiters;
    _Atomic uint32_t started;
    _Atomic uint32_t stopping;
    _Atomic uint32_t thread_count;
    fx_jobs_lock work_lock;
    fx_jobs_cond work_cond;
    fx_jobs_lock done_lock;
    fx_jobs_cond done_cond;
    fx_jobs_lock start_lock;
};

/* ------------------------------------------------------------------------
 * Threads, locks, clocks
 * ------------------------------------------------------------------------ */

#if defined(FX_JOBS_WIN32)
static void lock_init(fx_jobs_lock *l) { InitializeSRWLock(l); }
static void lock_fini(fx_jobs_lock *l) { (void)l; }
static void lock_take(fx_jobs_lock *l) { AcquireSRWLockExclusive(l); }
static void lock_give(fx_jobs_lock *l) { ReleaseSRWLockExclusive(l); }
static void cond_init(fx_jobs_cond *c) { InitializeConditionVariable(c); }
static void cond_fini(fx_jobs_cond *c) { (void)c; }
static void cond_wait(fx_jobs_cond *c, fx_jobs_lock *l) { SleepConditionVariableSRW(c, l, INFINITE, 0); }
static void cond_signal(fx_jobs_cond *c) { WakeConditionVariable(c); }
static void cond_broadcast(fx_jobs_cond *c) { WakeAllConditionVariable(c); }
#elif defined(FX_JOBS_POSIX)
static void lock_init(fx_jobs_lock *l) { pthread_mutex_init(l, NULL); }
static void lock_fini(fx_jobs_lock *l) { pthread_mutex_destroy(l); }
static void lock_take(fx_jobs_lock *l) { pthread_mutex_lock(l); }
static void lock_give(fx_jobs_lock *l) { pthread_mutex_unlock(l); }
static void cond_init(fx_jobs_cond *c) { pthread_cond_init(c, NULL); }
static void cond_fini(fx_jobs_cond *c) { pthread_cond_destroy(c); }
static void cond_wait(fx_jobs_cond *c, fx_jobs_lock *l) { pthread_cond_wait(c, l); }
static void cond_signal(fx_jobs_cond *c) { pthread_cond_signal(c); }
static void cond_broadcast(fx_jobs_cond *c) { pthread_cond_broadcast(c); }
#else
static void lock_init(fx_jobs_lock *l) { *l = 0; }
static void lock_fini(fx_jobs_lock *l) { (void)l; }
static void lock_take(fx_jobs_lock *l) { (void)l; }
static void lock_give(fx_jobs_lock *l) { (void)l; }
static void cond_init(fx_jobs_cond *c) { *c = 0; }
static void cond_fini(fx_jobs_cond *c) { (void)c; }
static void cond_wait(fx_jobs_cond *c, fx_jobs_lock *l) { (void)c; (void)l; }
static void cond_signal(fx_jobs_cond *c) { (void)c; }
static void cond_broadcast(fx_jobs_cond *c) { (void)c; }
#endif

/* Nanoseconds on a monotonic clock, for bounding a spin. */
static uint64_t now_ns(const fx_jobs_jobs *j) {
#if defined(FX_JOBS_WIN32)
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    uint64_t q = (uint64_t)t.QuadPart, f = j->ticks_per_second;
    return q / f * 1000000000u + q % f * 1000000000u / f;
#elif defined(FX_JOBS_POSIX)
    (void)j;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
#else
    (void)j;
    return 0;
#endif
}

static uint64_t now_us(const fx_jobs_jobs *j) { return now_ns(j) / 1000u; }

/* A bounded spin: `more` says whether to keep going. Each turn pauses a
 * little longer than the one before, up to 32 pauses, so a spinning thread
 * does not keep pulling at the cache lines the busy ones write. The clock is
 * read when the spin begins and every 16 turns after: a spin that never
 * happens never reads it. */
typedef struct spinner {
    uint64_t until;
    uint32_t turns;
    /* Pauses between two looks, if not 0; else a few more each time. */
    uint32_t cap;
} spinner;

/* A thread waiting for a job looks often: it is waiting for an answer. */
static inline void spin_start(spinner *s) {
    s->turns = 0;
    s->cap = 0;
}

#if !defined(FX_JOBS_NO_THREADS)
/* An idle worker looks about once a microsecond: it is waiting for work,
 * every look at the queue is a cache line taken from the thread filling it,
 * and what piles up meanwhile it takes in one go. */
static inline void spin_start_idle(const fx_jobs_jobs *j, spinner *s) {
    s->turns = 0;
    s->cap = j->poll_pauses;
}
#endif

static bool spin_more(const fx_jobs_jobs *j, spinner *s) {
    if (!j->spin_us) return false;
    if (s->turns == 0) s->until = now_us(j) + j->spin_us;
    uint32_t pauses = s->turns < 5 ? 1u << s->turns : 32u;
    if (s->cap > pauses) pauses = s->cap;
    for (uint32_t k = 0; k < pauses; k++) fx_jobs_relax();
    if ((++s->turns & 15u) != 0) return true;
    return now_us(j) < s->until;
}

FX_JOBS_API int fx_jobs_threads_available(void) {
#if defined(FX_JOBS_NO_THREADS)
    return 0;
#else
    return 1;
#endif
}

FX_JOBS_API uint32_t fx_jobs_cpu_count(void) {
#if defined(FX_JOBS_WIN32)
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return n ? (uint32_t)n : 1u;
#elif defined(FX_JOBS_POSIX)
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (uint32_t)n : 1u;
#else
    return 1u;
#endif
}

FX_JOBS_API uint32_t fx_jobs_abi_version(void) { return FX_JOBS_ABI_VERSION; }

/* ------------------------------------------------------------------------
 * Atomics that are plain loads and stores for a scheduler of one thread
 * ------------------------------------------------------------------------ */

#define RELAXED memory_order_relaxed
#define ACQUIRE memory_order_acquire
#define RELEASE memory_order_release
#define SEQ memory_order_seq_cst
#define ACQ_REL memory_order_acq_rel

static inline uint32_t sub32(const fx_jobs_jobs *j, _Atomic uint32_t *p, uint32_t v) {
    if (j->mt) return atomic_fetch_sub_explicit(p, v, memory_order_acq_rel);
    uint32_t old = atomic_load_explicit(p, RELAXED);
    atomic_store_explicit(p, old - v, RELAXED);
    return old;
}

/* One more on a tally. A worker's own is written by it alone; the shared
 * one by anybody. Sequentially consistent either way: `done` is the first
 * half of the "wake whoever waits for all" check. */
static inline void count_up(fx_jobs_jobs *j, _Atomic uint32_t *p) {
    if (!j->mt) {
        atomic_store_explicit(p, atomic_load_explicit(p, RELAXED) + 1u, RELAXED);
    } else if ((void *)p < (void *)&j->tallies[1]) {
        atomic_fetch_add_explicit(p, 1u, SEQ);
    } else {
        atomic_store_explicit(p, atomic_load_explicit(p, RELAXED) + 1u, SEQ);
    }
}

/* Jobs spawned and not yet begun finishing. The started counts are read
 * before the spawned ones: neither shrinks, a job is spawned before it is
 * started, so the difference never goes below zero. */
static uint32_t live_jobs(const fx_jobs_jobs *j) {
    uint32_t started = 0, spawned = 0;
    uint32_t n = atomic_load_explicit(&((fx_jobs_jobs *)j)->started, ACQUIRE) ? atomic_load_explicit(&((fx_jobs_jobs *)j)->thread_count, RELAXED) + 1u : 1u;
    for (uint32_t k = 0; k < n; k++) started += atomic_load_explicit(&j->tallies[k].started, SEQ);
    for (uint32_t k = 0; k < n; k++) spawned += atomic_load_explicit(&j->tallies[k].spawned, SEQ);
    return spawned - started;
}

/* Some thread is between "begun finishing" and "finished": it will give a
 * slot back in a moment, without running anything of the caller's. */
static bool finishing(const fx_jobs_jobs *j) {
    uint32_t done = 0, started = 0;
    uint32_t n = atomic_load_explicit(&((fx_jobs_jobs *)j)->started, ACQUIRE) ? atomic_load_explicit(&((fx_jobs_jobs *)j)->thread_count, RELAXED) + 1u : 1u;
    for (uint32_t k = 0; k < n; k++) done += atomic_load_explicit(&j->tallies[k].done, SEQ);
    for (uint32_t k = 0; k < n; k++) started += atomic_load_explicit(&j->tallies[k].started, SEQ);
    return started != done;
}

/* Every job spawned so far has finished, all the way. The same order: if
 * the done counts read now equal the spawned counts read after, then at
 * some moment between the two the scheduler was empty. */
static bool all_finished(const fx_jobs_jobs *j) {
    uint32_t done = 0, spawned = 0;
    uint32_t n = atomic_load_explicit(&((fx_jobs_jobs *)j)->started, ACQUIRE) ? atomic_load_explicit(&((fx_jobs_jobs *)j)->thread_count, RELAXED) + 1u : 1u;
    for (uint32_t k = 0; k < n; k++) done += atomic_load_explicit(&j->tallies[k].done, SEQ);
    for (uint32_t k = 0; k < n; k++) spawned += atomic_load_explicit(&j->tallies[k].spawned, SEQ);
    return spawned == done;
}

static inline uint64_t gen_of(uint64_t state) { return state >> 32; }
static inline uint32_t next_generation(uint32_t g) { return g + 1u ? g + 1u : 1u; }

/* ------------------------------------------------------------------------
 * Free lists: slots and edges, each a stack with an ABA tag
 * ------------------------------------------------------------------------ */

static inline _Atomic uint32_t *slot_link(fx_jobs_jobs *j, uint32_t i) { return &j->slots[i].next_free; }
static inline _Atomic uint32_t *edge_link(fx_jobs_jobs *j, uint32_t i) { return &j->edges[i].next; }

typedef _Atomic uint32_t *(*link_fn)(fx_jobs_jobs *, uint32_t);

static inline uint32_t stack_pop(fx_jobs_jobs *j, _Atomic uint64_t *head, link_fn link) {
    if (!j->mt) {
        uint64_t h = atomic_load_explicit(head, RELAXED);
        uint32_t i = (uint32_t)h;
        if (i == END) return END;
        atomic_store_explicit(head, (h & 0xffffffff00000000u) | atomic_load_explicit(link(j, i), RELAXED), RELAXED);
        return i;
    }
    uint64_t h = atomic_load_explicit(head, ACQUIRE);
    for (;;) {
        uint32_t i = (uint32_t)h;
        if (i == END) return END;
        uint32_t next = atomic_load_explicit(link(j, i), RELAXED);
        uint64_t nh = (((h >> 32) + 1u) << 32) | next;
        if (atomic_compare_exchange_weak_explicit(head, &h, nh, ACQUIRE, ACQUIRE)) {
            /* The next spawn's slot was most likely last written by a
             * worker: start fetching it now. */
            if (link == slot_link && next != END) prefetch_slot(&j->slots[next]);
            return i;
        }
    }
}

/* Push the chain first..last, already linked through `link`. */
static inline void stack_push_chain(fx_jobs_jobs *j, _Atomic uint64_t *head, link_fn link, uint32_t first, uint32_t last) {
    if (!j->mt) {
        uint64_t h = atomic_load_explicit(head, RELAXED);
        atomic_store_explicit(link(j, last), (uint32_t)h, RELAXED);
        atomic_store_explicit(head, (h & 0xffffffff00000000u) | first, RELAXED);
        return;
    }
    uint64_t h = atomic_load_explicit(head, RELAXED);
    for (;;) {
        atomic_store_explicit(link(j, last), (uint32_t)h, RELAXED);
        uint64_t nh = (((h >> 32) + 1u) << 32) | first;
        if (atomic_compare_exchange_weak_explicit(head, &h, nh, RELEASE, RELAXED)) return;
    }
}

/* ------------------------------------------------------------------------
 * The ready queue
 * ------------------------------------------------------------------------ */

static void enqueue(fx_jobs_jobs *j, const uint32_t *items, uint32_t n) {
    if (!n) return;
    if (!j->mt) {
        uint32_t pos = atomic_load_explicit(&j->enq, RELAXED);
        for (uint32_t k = 0; k < n; k++) j->cells[(pos + k) & j->mask].value = items[k];
        atomic_store_explicit(&j->enq, pos + n, RELAXED);
        return;
    }
    /* Sequentially consistent: a sleeper's count is read after this. */
    uint32_t pos = atomic_fetch_add_explicit(&j->enq, n, SEQ);
    for (uint32_t k = 0; k < n; k++) {
        cell *c = &j->cells[(pos + k) & j->mask];
        while (atomic_load_explicit(&c->seq, ACQUIRE) != pos + k) fx_jobs_relax();
        c->value = items[k];
        atomic_store_explicit(&c->seq, pos + k + 1u, RELEASE);
    }
}

static uint32_t dequeue(fx_jobs_jobs *j) {
    if (!j->mt) {
        uint32_t pos = atomic_load_explicit(&j->deq, RELAXED);
        if (pos == atomic_load_explicit(&j->enq, RELAXED)) return END;
        atomic_store_explicit(&j->deq, pos + 1u, RELAXED);
        return j->cells[pos & j->mask].value;
    }
    uint32_t pos = atomic_load_explicit(&j->deq, RELAXED);
    for (;;) {
        cell *c = &j->cells[pos & j->mask];
        uint32_t seq = atomic_load_explicit(&c->seq, ACQUIRE);
        int32_t dif = (int32_t)(seq - (pos + 1u));
        if (dif == 0) {
            if (atomic_compare_exchange_weak_explicit(&j->deq, &pos, pos + 1u, RELAXED, RELAXED)) {
                uint32_t value = c->value;
                atomic_store_explicit(&c->seq, pos + j->mask + 1u, RELEASE);
                return value;
            }
        } else if (dif < 0) {
            return END;
        } else {
            pos = atomic_load_explicit(&j->deq, RELAXED);
        }
    }
}

#if !defined(FX_JOBS_NO_THREADS)
/* Up to `max` jobs in one claim: the run of cells from the head that are
 * filled, taken with one compare-and-swap. */
static uint32_t dequeue_many(fx_jobs_jobs *j, uint32_t *out, uint32_t max) {
    uint32_t pos = atomic_load_explicit(&j->deq, RELAXED);
    for (;;) {
        uint32_t k = 0;
        while (k < max && atomic_load_explicit(&j->cells[(pos + k) & j->mask].seq, ACQUIRE) == pos + k + 1u) k++;
        if (k == 0) {
            uint32_t seq = atomic_load_explicit(&j->cells[pos & j->mask].seq, ACQUIRE);
            if ((int32_t)(seq - (pos + 1u)) < 0) return 0;
            pos = atomic_load_explicit(&j->deq, RELAXED);
            continue;
        }
        if (atomic_compare_exchange_weak_explicit(&j->deq, &pos, pos + k, RELAXED, RELAXED)) {
            for (uint32_t m = 0; m < k; m++) {
                cell *c = &j->cells[(pos + m) & j->mask];
                out[m] = c->value;
                atomic_store_explicit(&c->seq, pos + m + j->mask + 1u, RELEASE);
            }
            return k;
        }
    }
}
#endif

/* Nothing reserved and not yet taken. Sequentially consistent: it is the
 * second half of every "sleep unless there is work" check. */
static inline bool queue_empty(fx_jobs_jobs *j) {
    return atomic_load_explicit(&j->enq, SEQ) == atomic_load_explicit(&j->deq, SEQ);
}

/* ------------------------------------------------------------------------
 * Inboxes: a worker's batch, which anyone idle may take from
 * ------------------------------------------------------------------------ */

static inline uint32_t worker_total(const fx_jobs_jobs *j) {
    return atomic_load_explicit(&((fx_jobs_jobs *)j)->started, ACQUIRE) ? atomic_load_explicit(&((fx_jobs_jobs *)j)->thread_count, RELAXED) : 0u;
}

/* One job from some worker's inbox, or END. */
static uint32_t steal_inbox(fx_jobs_jobs *j) {
    uint32_t n = worker_total(j);
    for (uint32_t w = 0; w < n; w++) {
        inbox *box = &j->inboxes[w];
        for (uint32_t m = 0; m < INBOX; m++) {
            if (atomic_load_explicit(&box->item[m], RELAXED) == END) continue;
            uint32_t i = atomic_exchange_explicit(&box->item[m], END, ACQ_REL);
            if (i != END) return i;
        }
    }
    return END;
}

#if !defined(FX_JOBS_NO_THREADS)
static bool inbox_waiting(fx_jobs_jobs *j) {
    uint32_t n = worker_total(j);
    for (uint32_t w = 0; w < n; w++) {
        for (uint32_t m = 0; m < INBOX; m++) {
            if (atomic_load_explicit(&j->inboxes[w].item[m], RELAXED) != END) return true;
        }
    }
    return false;
}
#endif

/* A job from the queue, or else from an inbox. */
static inline uint32_t take(fx_jobs_jobs *j) {
    uint32_t i = dequeue(j);
    return i != END ? i : steal_inbox(j);
}

/* ------------------------------------------------------------------------
 * Waking
 * ------------------------------------------------------------------------ */

static void wake_waiters(fx_jobs_jobs *j) {
    lock_take(&j->done_lock);
    cond_broadcast(&j->done_cond);
    lock_give(&j->done_lock);
}

/* `n` jobs were just queued. */
static void wake_for(fx_jobs_jobs *j, uint32_t n) {
    if (!j->mt) return;
    uint32_t asleep = atomic_load_explicit(&j->sleepers, SEQ);
    if (asleep) {
        lock_take(&j->work_lock);
        if (n >= asleep) {
            cond_broadcast(&j->work_cond);
        } else {
            for (uint32_t k = 0; k < n; k++) cond_signal(&j->work_cond);
        }
        lock_give(&j->work_lock);
    } else if (atomic_load_explicit(&j->thread_count, RELAXED) == 0 &&
               atomic_load_explicit(&j->parked_waiters, SEQ) != 0) {
        /* No workers: whoever is asleep in a wait is who runs it. */
        wake_waiters(j);
    }
}

/* ------------------------------------------------------------------------
 * Running and finishing
 * ------------------------------------------------------------------------ */

static inline bool handle_done(const fx_jobs_jobs *j, fx_jobs_handle h) {
    uint32_t index = FX_JOBS_HANDLE_INDEX(h), generation = FX_JOBS_HANDLE_GENERATION(h);
    if (generation == 0 || index >= j->capacity) return true;
    slot *s = &j->slots[index];
    return gen_of(atomic_load_explicit(&s->state, j->mt ? SEQ : RELAXED)) != generation;
}

/* ------------------------------------------------------------------------
 * Hoards: freed slots a worker gives back in bunches
 * ------------------------------------------------------------------------ */

/* Put the chain starting at `first` (linked through next_free, ending in
 * END) on the free list. */
static void free_chain(fx_jobs_jobs *j, uint32_t first) {
    if (first == END) return;
    uint32_t last = first;
    for (;;) {
        uint32_t next = atomic_load_explicit(&j->slots[last].next_free, RELAXED);
        if (next == END) break;
        last = next;
    }
    stack_push_chain(j, &j->free_slots, slot_link, first, last);
}

/* Give a worker's hoard back. While it is in hand it is in no list: the
 * mover count says so to a spawner that finds none. */
static void hoard_give_back(fx_jobs_jobs *j, tally *t) {
    t->hoard_count = 0;
    if (atomic_load_explicit(&t->hoard, RELAXED) == END) return;
    atomic_fetch_add_explicit(&j->movers, 1, SEQ);
    free_chain(j, atomic_exchange_explicit(&t->hoard, END, ACQ_REL));
    atomic_fetch_sub_explicit(&j->movers, 1, SEQ);
}

/* A slot out of some worker's hoard, the rest of it given back; or END. */
static uint32_t hoard_take(fx_jobs_jobs *j) {
    uint32_t n = worker_total(j);
    for (uint32_t w = 0; w < n; w++) {
        tally *t = &j->tallies[w + 1];
        if (atomic_load_explicit(&t->hoard, SEQ) == END) continue;
        atomic_fetch_add_explicit(&j->movers, 1, SEQ);
        uint32_t first = atomic_exchange_explicit(&t->hoard, END, ACQ_REL);
        if (first != END) free_chain(j, atomic_load_explicit(&j->slots[first].next_free, RELAXED));
        atomic_fetch_sub_explicit(&j->movers, 1, SEQ);
        if (first != END) return first;
    }
    return END;
}

/* Release what waits on slot `i`, free it, say so. Returns a job made ready
 * that this thread should run next, if `chain` and there is one. */
static uint32_t finish(fx_jobs_jobs *j, uint32_t i, bool chain, tally *t) {
    slot *s = &j->slots[i];
    /* Begun finishing: `pending` stops counting it before anyone can see it
     * done. */
    count_up(j, &t->started);

    uint64_t old;
    uint64_t closed = ((uint64_t)next_generation((uint32_t)gen_of(atomic_load_explicit(&s->state, RELAXED))) << 32) | END;
    if (j->mt) {
        old = atomic_exchange_explicit(&s->state, closed, SEQ);
        if (atomic_load_explicit(&s->waiters, SEQ) != 0) wake_waiters(j);
    } else {
        old = atomic_load_explicit(&s->state, RELAXED);
        atomic_store_explicit(&s->state, closed, RELAXED);
    }

    uint32_t next_run = END;
    uint32_t ready[32];
    uint32_t ready_count = 0;
    uint32_t first = (uint32_t)old, last = END;
    for (uint32_t e = first; e != END;) {
        edge *ed = &j->edges[e];
        uint32_t to = ed->to;
        uint32_t next = atomic_load_explicit(&ed->next, RELAXED);
        if (sub32(j, &j->slots[to].pending, 1) == 1) {
            if (chain && next_run == END) {
                next_run = to;
            } else {
                ready[ready_count++] = to;
                if (ready_count == 32) {
                    enqueue(j, ready, ready_count);
                    wake_for(j, ready_count);
                    ready_count = 0;
                }
            }
        }
        last = e;
        e = next;
    }
    if (first != END) stack_push_chain(j, &j->free_edges, edge_link, first, last);
    if (t->index != END) {
        /* A worker's: onto its hoard, given back sixteen at a time. */
        uint32_t h = atomic_load_explicit(&t->hoard, RELAXED);
        do {
            atomic_store_explicit(&s->next_free, h, RELAXED);
        } while (!atomic_compare_exchange_weak_explicit(&t->hoard, &h, i, RELEASE, RELAXED));
        if (++t->hoard_count >= HOARD) hoard_give_back(j, t);
    } else {
        stack_push_chain(j, &j->free_slots, slot_link, i, i);
    }
    if (ready_count) {
        enqueue(j, ready, ready_count);
        wake_for(j, ready_count);
    }

    count_up(j, &t->done);
    if (j->mt && atomic_load_explicit(&j->all_waiters, SEQ) != 0 && all_finished(j)) wake_waiters(j);
    return next_run;
}

/* Run `i`, then whatever it made ready for this thread, and so on. */
static void run_chain(fx_jobs_jobs *j, uint32_t i, tally *t) {
    while (i != END) {
        slot *s = &j->slots[i];
        s->fn(s->payload);
        i = finish(j, i, true, t);
    }
}

/* ------------------------------------------------------------------------
 * One thread's scheduler: the same steps as above with nothing to share,
 * straight-line. What a browser build runs, and every scheduler with no
 * workers that is not marked thread-safe.
 * ------------------------------------------------------------------------ */

#define LD(p) atomic_load_explicit((p), RELAXED)
#define ST(p, v) atomic_store_explicit((p), (v), RELAXED)
#define HIGH_HALF 0xffffffff00000000u

static inline bool alone_done(const fx_jobs_jobs *j, fx_jobs_handle h) {
    uint32_t index = FX_JOBS_HANDLE_INDEX(h), generation = FX_JOBS_HANDLE_GENERATION(h);
    if (generation == 0 || index >= j->capacity) return true;
    return gen_of(LD(&j->slots[index].state)) != generation;
}

static inline uint32_t alone_take(fx_jobs_jobs *j) {
    uint32_t pos = LD(&j->deq);
    if (pos == LD(&j->enq)) return END;
    ST(&j->deq, pos + 1u);
    return j->cells[pos & j->mask].value;
}

static inline void alone_put(fx_jobs_jobs *j, uint32_t i) {
    uint32_t pos = LD(&j->enq);
    j->cells[pos & j->mask].value = i;
    ST(&j->enq, pos + 1u);
}

/* What waits on a finished job, released. */
static inline uint32_t alone_release(fx_jobs_jobs *j, uint32_t first, bool chain) {
    uint32_t next_run = END;
    {
        uint32_t last = first;
        for (uint32_t e = first; e != END;) {
            edge *ed = &j->edges[e];
            uint32_t to = ed->to;
            uint32_t next = LD(&ed->next);
            uint32_t left = LD(&j->slots[to].pending) - 1u;
            ST(&j->slots[to].pending, left);
            if (left == 0) {
                if (chain && next_run == END) next_run = to;
                else alone_put(j, to);
            }
            last = e;
            e = next;
        }
        uint64_t h = LD(&j->free_edges);
        ST(&j->edges[last].next, (uint32_t)h);
        ST(&j->free_edges, (h & HIGH_HALF) | first);
    }
    return next_run;
}

static inline uint32_t alone_finish(fx_jobs_jobs *j, uint32_t i, bool chain) {
    slot *s = &j->slots[i];
    uint64_t old = LD(&s->state);
    ST(&s->state, ((uint64_t)next_generation((uint32_t)gen_of(old)) << 32) | END);
    /* Most jobs have nothing waiting on them. */
    uint32_t next_run = FX_LIKELY((uint32_t)old == END) ? END : alone_release(j, (uint32_t)old, chain);
    uint64_t h = LD(&j->free_slots);
    ST(&s->next_free, (uint32_t)h);
    ST(&j->free_slots, (h & HIGH_HALF) | i);
    ST(&j->tallies[0].done, LD(&j->tallies[0].done) + 1u);
    return next_run;
}

static inline void alone_run(fx_jobs_jobs *j, uint32_t i) {
    while (i != END) {
        slot *s = &j->slots[i];
        s->fn(s->payload);
        i = alone_finish(j, i, true);
    }
}

/* ------------------------------------------------------------------------
 * Workers
 * ------------------------------------------------------------------------ */

#if !defined(FX_JOBS_NO_THREADS)
static void worker_loop(fx_jobs_jobs *j, tally *t) {
    inbox *box = &j->inboxes[t->index];
    spinner sp;
    for (;;) {
        /* This worker's share: the queue's depth over the threads taking
         * from it, at least one, at most an inbox. */
        uint32_t depth = atomic_load_explicit(&j->enq, RELAXED) - atomic_load_explicit(&j->deq, RELAXED);
        uint32_t share = depth / (atomic_load_explicit(&j->thread_count, RELAXED) + 1u);
        share = share < 1u ? 1u : share > INBOX ? INBOX : share;
        uint32_t got[INBOX];
        uint32_t n = dequeue_many(j, got, share);
        if (n == 1) {
            run_chain(j, got[0], t);
            continue;
        }
        if (n > 1) {
            for (uint32_t m = 0; m < n; m++) atomic_store_explicit(&box->item[m], got[m], RELEASE);
            for (uint32_t m = 0; m < n; m++) {
                uint32_t i = atomic_exchange_explicit(&box->item[m], END, ACQ_REL);
                if (i != END) run_chain(j, i, t);
            }
            continue;
        }
        uint32_t i = steal_inbox(j);
        if (i != END) {
            run_chain(j, i, t);
            continue;
        }

        /* Out of work: the slots it freed go back before it waits. */
        hoard_give_back(j, t);
        bool found = false;
        spin_start_idle(j, &sp);
        while (spin_more(j, &sp)) {
            if (!queue_empty(j) || ((sp.turns & 3u) == 0 && inbox_waiting(j)) ||
                atomic_load_explicit(&j->stopping, RELAXED)) {
                found = true;
                break;
            }
        }
        if (found && !atomic_load_explicit(&j->stopping, RELAXED)) continue;

        lock_take(&j->work_lock);
        atomic_fetch_add_explicit(&j->sleepers, 1, SEQ);
        while (queue_empty(j) && !atomic_load_explicit(&j->stopping, SEQ)) cond_wait(&j->work_cond, &j->work_lock);
        atomic_fetch_sub_explicit(&j->sleepers, 1, SEQ);
        bool stop = atomic_load_explicit(&j->stopping, SEQ) && queue_empty(j);
        lock_give(&j->work_lock);
        if (stop) return;
    }
}
#endif

#if defined(FX_JOBS_WIN32)
static DWORD WINAPI worker_entry(LPVOID arg) {
    worker_loop(((tally *)arg)->owner, (tally *)arg);
    return 0;
}
#elif defined(FX_JOBS_POSIX)
static void *worker_entry(void *arg) {
    worker_loop(((tally *)arg)->owner, (tally *)arg);
    return NULL;
}
#endif

static bool thread_start(fx_jobs_jobs *j, fx_jobs_thread *t, tally *arg) {
#if defined(FX_JOBS_WIN32)
    *t = CreateThread(NULL, j->stack_size, worker_entry, arg, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    return *t != NULL;
#elif defined(FX_JOBS_POSIX)
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return false;
    pthread_attr_setstacksize(&attr, j->stack_size);
    int r = pthread_create(t, &attr, worker_entry, arg);
    pthread_attr_destroy(&attr);
    return r == 0;
#else
    (void)j;
    (void)t;
    (void)arg;
    return false;
#endif
}

static void thread_join(fx_jobs_thread t) {
#if defined(FX_JOBS_WIN32)
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
#elif defined(FX_JOBS_POSIX)
    pthread_join(t, NULL);
#else
    (void)t;
#endif
}

/* Workers start with the first job, not in fx_jobs_create: a scheduler that is
 * made and never used costs no threads. */
static void start_workers(fx_jobs_jobs *j) {
    if (!j->mt) {
        atomic_store_explicit(&j->started, 1, RELAXED);
        return;
    }
    lock_take(&j->start_lock);
    if (!atomic_load_explicit(&j->started, RELAXED)) {
        uint32_t made = 0;
        while (made < j->workers_wanted && thread_start(j, &j->threads[made], &j->tallies[made + 1])) made++;
        atomic_store_explicit(&j->thread_count, made, SEQ);
        atomic_store_explicit(&j->started, 1, RELEASE);
    }
    lock_give(&j->start_lock);
}

static inline void ensure_started(fx_jobs_jobs *j) {
    if (!atomic_load_explicit(&j->started, ACQUIRE)) start_workers(j);
}

/* ------------------------------------------------------------------------
 * Making and unmaking
 * ------------------------------------------------------------------------ */

#if !defined(FX_JOBS_NO_LIBC)
/* The C library's, aligned by hand: the original pointer sits just below. */
static void *libc_alloc(void *context, size_t size, size_t alignment) {
    (void)context;
    if (alignment < sizeof(void *)) alignment = sizeof(void *);
    unsigned char *raw = (unsigned char *)malloc(size + alignment + sizeof(void *));
    if (!raw) return NULL;
    uintptr_t at = ((uintptr_t)(raw + sizeof(void *)) + alignment - 1) & ~(uintptr_t)(alignment - 1);
    ((void **)at)[-1] = raw;
    return (void *)at;
}

static void libc_free(void *context, void *memory, size_t size, size_t alignment) {
    (void)context;
    (void)size;
    (void)alignment;
    if (memory) free(((void **)memory)[-1]);
}
#endif

FX_JOBS_API void fx_jobs_options_init(fx_jobs_options *o) {
    if (!o) return;
    o->workers = FX_JOBS_WORKERS_AUTO;
    o->capacity = 4096;
    o->edges = 8192;
    o->flags = FX_JOBS_THREAD_SAFE;
    o->spin_us = DEFAULT_SPIN_US;
    o->reserved = 0;
    o->stack_size = 0;
    o->allocator.alloc = NULL;
    o->allocator.free = NULL;
    o->allocator.context = NULL;
}

static size_t align_up(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

/* How many pauses make about a microsecond here: a pause is a few cycles on
 * some processors and over a hundred on others. The quickest of a few
 * tries, in case one is interrupted. */
static uint32_t pauses_per_microsecond(const fx_jobs_jobs *j) {
#if defined(FX_JOBS_NO_THREADS)
    (void)j;
    return 32u;
#else
    uint64_t best = ~(uint64_t)0;
    for (int r = 0; r < 3; r++) {
        uint64_t t0 = now_ns(j);
        for (int k = 0; k < 1024; k++) fx_jobs_relax();
        uint64_t t = now_ns(j) - t0;
        if (t < best) best = t;
    }
    uint64_t n = best ? (uint64_t)1024 * 1000u / best : 4096u;
    return n < 32u ? 32u : n > 4096u ? 4096u : (uint32_t)n;
#endif
}

FX_JOBS_API fx_jobs_status fx_jobs_create(const fx_jobs_options *options, fx_jobs_jobs **out) {
    if (!options || !out) return FX_JOBS_INVALID_ARGUMENT;
    *out = NULL;
    if (options->capacity > (1u << 30) || options->edges >= END) return FX_JOBS_INVALID_ARGUMENT;

    fx_jobs_allocator allocator = options->allocator;
    if (!allocator.alloc || !allocator.free) {
#if defined(FX_JOBS_NO_LIBC)
        return FX_JOBS_INVALID_ARGUMENT;
#else
        allocator.alloc = libc_alloc;
        allocator.free = libc_free;
        allocator.context = NULL;
#endif
    }

    uint32_t workers = 0;
    bool threaded = false;
#if !defined(FX_JOBS_NO_THREADS)
    workers = options->workers == FX_JOBS_WORKERS_AUTO ? fx_jobs_cpu_count() - 1u : options->workers;
    threaded = workers != 0 || (options->flags & FX_JOBS_THREAD_SAFE) != 0;
#endif

    uint32_t ring = 1;
    while (ring < options->capacity) ring <<= 1;

    size_t at = align_up(sizeof(fx_jobs_jobs), CACHE_LINE);
    size_t slots_at = at;
    at += (size_t)options->capacity * sizeof(slot);
    size_t edges_at = align_up(at, CACHE_LINE);
    at = edges_at + (size_t)options->edges * sizeof(edge);
    size_t cells_at = align_up(at, CACHE_LINE);
    at = cells_at + (size_t)ring * sizeof(cell);
    size_t threads_at = align_up(at, CACHE_LINE);
    at = threads_at + (size_t)workers * sizeof(fx_jobs_thread);
    size_t tallies_at = align_up(at, CACHE_LINE);
    at = tallies_at + ((size_t)workers + 1u) * sizeof(tally);
    size_t inboxes_at = align_up(at, CACHE_LINE);
    at = inboxes_at + (size_t)workers * sizeof(inbox);
    size_t size = align_up(at, CACHE_LINE);

    unsigned char *block = (unsigned char *)allocator.alloc(allocator.context, size, CACHE_LINE);
    if (!block) return FX_JOBS_OUT_OF_MEMORY;

    fx_jobs_jobs *j = (fx_jobs_jobs *)block;
    j->slots = (slot *)(block + slots_at);
    j->edges = (edge *)(block + edges_at);
    j->cells = (cell *)(block + cells_at);
    j->threads = (fx_jobs_thread *)(block + threads_at);
    j->tallies = (tally *)(block + tallies_at);
    j->inboxes = (inbox *)(block + inboxes_at);
    j->capacity = options->capacity;
    j->edge_count = options->edges;
    j->mask = ring - 1u;
    j->workers_wanted = workers;
    j->mt = threaded;
    j->spin_us = options->spin_us;
    j->stack_size = options->stack_size ? options->stack_size : DEFAULT_STACK;
    j->allocator = allocator;
    j->block = block;
    j->block_size = size;
#if defined(FX_JOBS_WIN32)
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    j->ticks_per_second = (uint64_t)f.QuadPart ? (uint64_t)f.QuadPart : 1u;
#endif

    for (uint32_t i = 0; i < j->capacity; i++) {
        slot *s = &j->slots[i];
        atomic_init(&s->state, ((uint64_t)1 << 32) | END);
        atomic_init(&s->pending, 0);
        atomic_init(&s->waiters, 0);
        atomic_init(&s->next_free, i + 1 < j->capacity ? i + 1 : END);
        s->reserved = 0;
        s->fn = NULL;
    }
    for (uint32_t i = 0; i < j->edge_count; i++) {
        atomic_init(&j->edges[i].next, i + 1 < j->edge_count ? i + 1 : END);
        j->edges[i].to = END;
    }
    for (uint32_t i = 0; i < ring; i++) {
        atomic_init(&j->cells[i].seq, i);
        j->cells[i].value = END;
    }
    atomic_init(&j->enq, 0);
    atomic_init(&j->deq, 0);
    atomic_init(&j->free_slots, j->capacity ? 0u : END);
    atomic_init(&j->free_edges, j->edge_count ? 0u : END);
    for (uint32_t k = 0; k <= workers; k++) {
        tally *t = &j->tallies[k];
        atomic_init(&t->spawned, 0);
        atomic_init(&t->started, 0);
        atomic_init(&t->done, 0);
        atomic_init(&t->hoard, END);
        t->owner = j;
        t->hoard_count = 0;
        t->index = k ? k - 1u : END;
    }
    for (uint32_t k = 0; k < workers; k++) {
        for (uint32_t m = 0; m < INBOX; m++) atomic_init(&j->inboxes[k].item[m], END);
    }
    atomic_init(&j->movers, 0);
    j->poll_pauses = threaded ? pauses_per_microsecond(j) : 32u;
    atomic_init(&j->sleepers, 0);
    atomic_init(&j->parked_waiters, 0);
    atomic_init(&j->all_waiters, 0);
    atomic_init(&j->started, 0);
    atomic_init(&j->stopping, 0);
    atomic_init(&j->thread_count, 0);
    lock_init(&j->work_lock);
    cond_init(&j->work_cond);
    lock_init(&j->done_lock);
    cond_init(&j->done_cond);
    lock_init(&j->start_lock);

    *out = j;
    return FX_JOBS_OK;
}

FX_JOBS_API void fx_jobs_destroy(fx_jobs_jobs *j) {
    if (!j) return;
    (void)fx_jobs_wait_all(j);

    uint32_t n = atomic_load_explicit(&j->thread_count, SEQ);
    if (n) {
        lock_take(&j->work_lock);
        atomic_store_explicit(&j->stopping, 1, SEQ);
        cond_broadcast(&j->work_cond);
        lock_give(&j->work_lock);
        for (uint32_t k = 0; k < n; k++) thread_join(j->threads[k]);
    }

    lock_fini(&j->work_lock);
    cond_fini(&j->work_cond);
    lock_fini(&j->done_lock);
    cond_fini(&j->done_cond);
    lock_fini(&j->start_lock);
    fx_jobs_allocator allocator = j->allocator;
    allocator.free(allocator.context, j->block, j->block_size, CACHE_LINE);
}

FX_JOBS_API uint32_t fx_jobs_worker_count(const fx_jobs_jobs *j) {
    if (!j) return 0;
    if (atomic_load_explicit(&j->started, ACQUIRE)) return atomic_load_explicit(&j->thread_count, RELAXED);
    return j->workers_wanted;
}

/* ------------------------------------------------------------------------
 * Spawning
 * ------------------------------------------------------------------------ */

/* At most FX_JOBS_PAYLOAD_SIZE bytes, without a call into the C library: every
 * copy here has a size the compiler knows, so each is a few moves. */
static inline void copy_bytes(unsigned char *to, const void *from, size_t n) {
    /* Two copies of a fixed size that overlap in the middle: one branch per
     * size class, none per byte. */
    const unsigned char *src = (const unsigned char *)from;
    if (n >= 16) {
        if (n >= 32) {
            __builtin_memcpy(to, src, 32);
            __builtin_memcpy(to + n - 32, src + n - 32, 32);
        } else {
            __builtin_memcpy(to, src, 16);
            __builtin_memcpy(to + n - 16, src + n - 16, 16);
        }
    } else if (n >= 8) {
        __builtin_memcpy(to, src, 8);
        __builtin_memcpy(to + n - 8, src + n - 8, 8);
    } else if (n >= 4) {
        __builtin_memcpy(to, src, 4);
        __builtin_memcpy(to + n - 4, src + n - 4, 4);
    } else if (n) {
        to[0] = src[0];
        to[n / 2] = src[n / 2];
        to[n - 1] = src[n - 1];
    }
}

/* Hang edge `e` on the job `dep`, for `to`. False if `dep` is done. */
static bool attach(fx_jobs_jobs *j, fx_jobs_handle dep, uint32_t e, uint32_t to) {
    slot *d = &j->slots[FX_JOBS_HANDLE_INDEX(dep)];
    uint64_t g = FX_JOBS_HANDLE_GENERATION(dep);
    edge *ed = &j->edges[e];
    ed->to = to;
    /* Acquire: a dependency seen done here must be done for its dependent
     * too, everything it wrote included. */
    uint64_t st = atomic_load_explicit(&d->state, j->mt ? ACQUIRE : RELAXED);
    if (!j->mt) {
        if (gen_of(st) != g) return false;
        atomic_store_explicit(&ed->next, (uint32_t)st, RELAXED);
        atomic_store_explicit(&d->state, (g << 32) | e, RELAXED);
        return true;
    }
    for (;;) {
        if (gen_of(st) != g) return false;
        atomic_store_explicit(&ed->next, (uint32_t)st, RELAXED);
        if (atomic_compare_exchange_weak_explicit(&d->state, &st, (g << 32) | e, RELEASE, ACQUIRE)) return true;
    }
}

static inline fx_jobs_status alone_spawn(fx_jobs_jobs *j, fx_jobs_fn fn, const void *payload, size_t size, fx_jobs_handle *out) {
    uint64_t head = LD(&j->free_slots);
    uint32_t i = (uint32_t)head;
    if (i == END) return FX_JOBS_TOO_MANY_JOBS;
    slot *s = &j->slots[i];
    ST(&j->free_slots, (head & HIGH_HALF) | LD(&s->next_free));
    s->fn = fn;
    copy_bytes(s->payload, payload, size);
    ST(&j->tallies[0].spawned, LD(&j->tallies[0].spawned) + 1u);
    alone_put(j, i);
    if (out) *out = (LD(&s->state) & HIGH_HALF) | i;
    return FX_JOBS_OK;
}

/* With dependencies, alone: nothing can finish while this runs, so every
 * attach succeeds. Edges are taken as it goes; run out, and the attaches
 * made are undone - newest first, each the head of its dependency's list -
 * and the edges relinked as they were. */
static FX_NOINLINE fx_jobs_status alone_spawn_after(fx_jobs_jobs *j, const fx_jobs_handle *after, size_t after_count, fx_jobs_fn fn,
                                                const void *payload, size_t size, fx_jobs_handle *out) {
    uint64_t head = LD(&j->free_slots);
    uint32_t i = (uint32_t)head;
    if (i == END) return FX_JOBS_TOO_MANY_JOBS;
    slot *s = &j->slots[i];

    uint64_t edges_head = LD(&j->free_edges);
    uint32_t take = (uint32_t)edges_head;
    uint32_t need = 0;
    for (size_t k = 0; k < after_count; k++) {
        if (alone_done(j, after[k])) continue;
        if (take == END) {
            uint32_t back = END;
            for (size_t r = k; r-- > 0;) {
                if (alone_done(j, after[r])) continue;
                slot *d = &j->slots[FX_JOBS_HANDLE_INDEX(after[r])];
                uint64_t st = LD(&d->state);
                uint32_t e = (uint32_t)st;
                ST(&d->state, (st & HIGH_HALF) | LD(&j->edges[e].next));
                ST(&j->edges[e].next, back);
                back = e;
            }
            return FX_JOBS_TOO_MANY_EDGES;
        }
        slot *d = &j->slots[FX_JOBS_HANDLE_INDEX(after[k])];
        edge *ed = &j->edges[take];
        uint32_t next_free = LD(&ed->next);
        uint64_t st = LD(&d->state);
        ed->to = i;
        ST(&ed->next, (uint32_t)st);
        ST(&d->state, (st & HIGH_HALF) | take);
        take = next_free;
        need++;
    }
    ST(&j->free_edges, (edges_head & HIGH_HALF) | take);

    ST(&j->free_slots, (head & HIGH_HALF) | LD(&s->next_free));
    s->fn = fn;
    copy_bytes(s->payload, payload, size);
    ST(&j->tallies[0].spawned, LD(&j->tallies[0].spawned) + 1u);
    if (need == 0) {
        alone_put(j, i);
    } else {
        ST(&s->pending, need);
    }
    if (out) *out = (LD(&s->state) & HIGH_HALF) | i;
    return FX_JOBS_OK;
}

static FX_NOINLINE fx_jobs_status spawn_shared(fx_jobs_jobs *j, const fx_jobs_handle *after, size_t after_count, fx_jobs_fn fn,
                                           const void *payload, size_t size, fx_jobs_handle *out);

/* The checks, and the one-thread case without dependencies inline; the rest
 * out of line, so that case pays for none of its registers. */
static FX_ALWAYS_INLINE fx_jobs_status spawn(fx_jobs_jobs *j, const fx_jobs_handle *after, size_t after_count, fx_jobs_fn fn,
                                   const void *payload, size_t size, fx_jobs_handle *out) {
    if (!j || !fn || size > FX_JOBS_PAYLOAD_SIZE || (size && !payload) || (after_count && !after)) return FX_JOBS_INVALID_ARGUMENT;
    if (!j->mt) {
        if (after_count == 0) return alone_spawn(j, fn, payload, size, out);
        return alone_spawn_after(j, after, after_count, fn, payload, size, out);
    }
    return spawn_shared(j, after, after_count, fn, payload, size, out);
}

static FX_NOINLINE fx_jobs_status spawn_shared(fx_jobs_jobs *j, const fx_jobs_handle *after, size_t after_count, fx_jobs_fn fn,
                                           const void *payload, size_t size, fx_jobs_handle *out) {
    ensure_started(j);

    uint32_t i = stack_pop(j, &j->free_slots, slot_link);
    /* A job just seen done may not have given its slot back yet: "full" is
     * only true once no finish is under way - and a finish gives the slot
     * back (to the free list, or to its worker's hoard) before it counts
     * itself done, so look once more after. */
    while (i == END) {
        bool busy = finishing(j);
        i = hoard_take(j);
        if (i != END) break;
        /* A hoard moving to the free list is in neither for a moment: look
         * at the list once more after seeing whether one is. */
        busy = busy || atomic_load_explicit(&j->movers, SEQ) != 0;
        i = stack_pop(j, &j->free_slots, slot_link);
        if (i != END || !busy) break;
        fx_jobs_relax();
    }
    if (i == END) return FX_JOBS_TOO_MANY_JOBS;
    slot *s = &j->slots[i];

    /* An edge for every dependency not done yet. One that finishes between
     * here and its attach gives its edge back; one done now stays done. */
    uint32_t need = 0;
    for (size_t k = 0; k < after_count; k++) need += !handle_done(j, after[k]);
    uint32_t reserved = END, reserved_count = 0, reserved_last = END;
    while (reserved_count < need) {
        uint32_t e = stack_pop(j, &j->free_edges, edge_link);
        if (e == END) {
            if (reserved != END) stack_push_chain(j, &j->free_edges, edge_link, reserved, reserved_last);
            stack_push_chain(j, &j->free_slots, slot_link, i, i);
            return FX_JOBS_TOO_MANY_EDGES;
        }
        atomic_store_explicit(&j->edges[e].next, reserved, RELAXED);
        if (reserved == END) reserved_last = e;
        reserved = e;
        reserved_count++;
    }

    s->fn = fn;
    copy_bytes(s->payload, payload, size);
    uint32_t generation = (uint32_t)gen_of(atomic_load_explicit(&s->state, RELAXED));
    count_up(j, &j->tallies[0].spawned);

    bool ready = true;
    if (need) {
        atomic_store_explicit(&s->pending, need + 1u, RELAXED);
        uint32_t unused = need;
        for (size_t k = 0; k < after_count && reserved != END; k++) {
            if (handle_done(j, after[k])) continue;
            uint32_t e = reserved;
            reserved = atomic_load_explicit(&j->edges[e].next, RELAXED);
            if (attach(j, after[k], e, i)) {
                unused--;
            } else {
                stack_push_chain(j, &j->free_edges, edge_link, e, e);
            }
        }
        if (reserved != END) stack_push_chain(j, &j->free_edges, edge_link, reserved, reserved_last);
        ready = sub32(j, &s->pending, unused + 1u) == unused + 1u;
    }

    if (ready) {
        enqueue(j, &i, 1);
        wake_for(j, 1);
    }
    if (out) *out = ((fx_jobs_handle)generation << 32) | i;
    return FX_JOBS_OK;
}

static FX_NOINLINE fx_jobs_status spawn_general(fx_jobs_jobs *j, const fx_jobs_handle *after, size_t after_count, fx_jobs_fn fn,
                                            const void *payload, size_t size, fx_jobs_handle *out) {
    return spawn(j, after, after_count, fn, payload, size, out);
}

/* The one-thread case straight through, with nothing else in the function
 * to save registers for; every other goes the long way. */
static FX_ALWAYS_INLINE bool spawn_alone_ok(const fx_jobs_jobs *j, fx_jobs_fn fn, const void *payload, size_t size) {
    return j && !j->mt && fn && size <= FX_JOBS_PAYLOAD_SIZE && (payload || !size);
}

FX_JOBS_API fx_jobs_status fx_jobs_spawn_after(fx_jobs_jobs *j, const fx_jobs_handle *after, size_t after_count, fx_jobs_fn fn,
                                   const void *payload, size_t size, fx_jobs_handle *out) {
    if (spawn_alone_ok(j, fn, payload, size)) {
        if (after_count == 0) return alone_spawn(j, fn, payload, size, out);
        if (after) return alone_spawn_after(j, after, after_count, fn, payload, size, out);
    }
    return spawn_general(j, after, after_count, fn, payload, size, out);
}

FX_JOBS_API fx_jobs_status fx_jobs_spawn(fx_jobs_jobs *j, fx_jobs_fn fn, const void *payload, size_t size, fx_jobs_handle *out) {
    if (spawn_alone_ok(j, fn, payload, size)) return alone_spawn(j, fn, payload, size, out);
    return spawn_general(j, NULL, 0, fn, payload, size, out);
}

/* Up to `n` jobs at once, each the same function and payload: one count
 * update, one queue reservation, one wake-up. How many it made. */
static uint32_t spawn_many(fx_jobs_jobs *j, fx_jobs_fn fn, const void *payload, size_t size, uint32_t n, fx_jobs_handle *out) {
    uint32_t made[MAX_HELPERS];
    uint32_t count = 0;
    if (n > MAX_HELPERS) n = MAX_HELPERS;
    while (count < n) {
        uint32_t i = stack_pop(j, &j->free_slots, slot_link);
        if (i == END) break;
        slot *s = &j->slots[i];
        s->fn = fn;
        copy_bytes(s->payload, payload, size);
        out[count] = ((fx_jobs_handle)gen_of(atomic_load_explicit(&s->state, RELAXED)) << 32) | i;
        made[count++] = i;
    }
    if (!count) return 0;
    atomic_fetch_add_explicit(&j->tallies[0].spawned, count, SEQ);
    enqueue(j, made, count);
    wake_for(j, count);
    return count;
}

/* ------------------------------------------------------------------------
 * Asking and waiting
 * ------------------------------------------------------------------------ */

FX_JOBS_API int fx_jobs_is_done(const fx_jobs_jobs *j, fx_jobs_handle h) {
    if (!j) return 1;
    return handle_done(j, h);
}

FX_JOBS_API uint32_t fx_jobs_pending(const fx_jobs_jobs *j) {
    if (!j) return 0;
    if (!j->mt) return LD(&j->tallies[0].spawned) - LD(&j->tallies[0].done);
    return live_jobs(j);
}

static inline bool all_done(fx_jobs_jobs *j) {
    if (!j->mt) return LD(&j->tallies[0].spawned) == LD(&j->tallies[0].done);
    return all_finished(j);
}

static FX_NOINLINE fx_jobs_status wait_shared(fx_jobs_jobs *j, fx_jobs_handle h);

FX_JOBS_API fx_jobs_status fx_jobs_wait(fx_jobs_jobs *j, fx_jobs_handle h) {
    if (!j) return FX_JOBS_INVALID_ARGUMENT;
    if (!j->mt) {
        for (;;) {
            if (alone_done(j, h)) return FX_JOBS_OK;
            uint32_t i = alone_take(j);
            if (i == END) return FX_JOBS_DEADLOCK;
            alone_run(j, i);
        }
    }
    return wait_shared(j, h);
}

static FX_NOINLINE fx_jobs_status wait_shared(fx_jobs_jobs *j, fx_jobs_handle h) {
    if (handle_done(j, h)) return FX_JOBS_OK;
    spinner sp;
    spin_start(&sp);
    for (;;) {
        uint32_t i = take(j);
        if (i != END) {
            run_chain(j, i, &j->tallies[0]);
            if (handle_done(j, h)) return FX_JOBS_OK;
            spin_start(&sp);
            continue;
        }
        if (handle_done(j, h)) return FX_JOBS_OK;
        if (!j->mt) return FX_JOBS_DEADLOCK;
        if (spin_more(j, &sp)) continue;

        /* Asleep until this slot's job finishes, or - with no workers -
         * until there is something to run. */
        slot *s = &j->slots[FX_JOBS_HANDLE_INDEX(h)];
        atomic_fetch_add_explicit(&s->waiters, 1, SEQ);
        lock_take(&j->done_lock);
        atomic_fetch_add_explicit(&j->parked_waiters, 1, SEQ);
        while (!handle_done(j, h) && queue_empty(j)) cond_wait(&j->done_cond, &j->done_lock);
        atomic_fetch_sub_explicit(&j->parked_waiters, 1, SEQ);
        lock_give(&j->done_lock);
        atomic_fetch_sub_explicit(&s->waiters, 1, SEQ);
        spin_start(&sp);
    }
}

static FX_NOINLINE fx_jobs_status wait_all_shared(fx_jobs_jobs *j);

FX_JOBS_API fx_jobs_status fx_jobs_wait_all(fx_jobs_jobs *j) {
    if (!j) return FX_JOBS_INVALID_ARGUMENT;
    if (!j->mt) {
        for (;;) {
            if (LD(&j->tallies[0].spawned) == LD(&j->tallies[0].done)) return FX_JOBS_OK;
            uint32_t i = alone_take(j);
            if (i == END) return FX_JOBS_DEADLOCK;
            alone_run(j, i);
        }
    }
    return wait_all_shared(j);
}

static FX_NOINLINE fx_jobs_status wait_all_shared(fx_jobs_jobs *j) {
    spinner sp;
    spin_start(&sp);
    for (;;) {
        if (all_done(j)) return FX_JOBS_OK;
        uint32_t i = take(j);
        if (i != END) {
            run_chain(j, i, &j->tallies[0]);
            spin_start(&sp);
            continue;
        }
        if (!j->mt) return all_done(j) ? FX_JOBS_OK : FX_JOBS_DEADLOCK;
        if (spin_more(j, &sp)) continue;

        atomic_fetch_add_explicit(&j->all_waiters, 1, SEQ);
        lock_take(&j->done_lock);
        atomic_fetch_add_explicit(&j->parked_waiters, 1, SEQ);
        while (!all_done(j) && queue_empty(j)) cond_wait(&j->done_cond, &j->done_lock);
        atomic_fetch_sub_explicit(&j->parked_waiters, 1, SEQ);
        lock_give(&j->done_lock);
        atomic_fetch_sub_explicit(&j->all_waiters, 1, SEQ);
        spin_start(&sp);
    }
}

FX_JOBS_API int fx_jobs_run_one(fx_jobs_jobs *j) {
    if (!j) return 0;
    if (!j->mt) {
        uint32_t i = alone_take(j);
        if (i == END) return 0;
        slot *s = &j->slots[i];
        s->fn(s->payload);
        /* One job, as asked: what it made ready goes to the queue. */
        (void)alone_finish(j, i, false);
        return 1;
    }
    uint32_t i = take(j);
    if (i == END) return 0;
    slot *s = &j->slots[i];
    s->fn(s->payload);
    (void)finish(j, i, false, &j->tallies[0]);
    return 1;
}

FX_JOBS_API size_t fx_jobs_run_up_to(fx_jobs_jobs *j, size_t limit) {
    size_t ran = 0;
    while (ran < limit && fx_jobs_run_one(j)) ran++;
    return ran;
}

/* ------------------------------------------------------------------------
 * Fork and join
 * ------------------------------------------------------------------------ */

typedef struct range {
    fx_jobs_range_fn fn;
    void *context;
    size_t count;
    size_t grain;
    size_t chunks;
    _Atomic size_t next;
} range;

static void range_run(range *r) {
    for (;;) {
        size_t c = atomic_fetch_add_explicit(&r->next, 1, RELAXED);
        if (c >= r->chunks) return;
        size_t begin = c * r->grain;
        size_t end = r->count - begin > r->grain ? begin + r->grain : r->count;
        r->fn(r->context, begin, end);
    }
}

/* A helper: claims chunks until there are none. One that starts after the
 * caller took the last does nothing. */
static void range_helper(void *payload) {
    range *r = *(range **)payload;
    range_run(r);
}

FX_JOBS_API void fx_jobs_for_each(fx_jobs_jobs *j, size_t count, size_t chunk, fx_jobs_range_fn fn, void *context) {
    if (!j || !fn || count == 0) return;
    size_t grain = chunk ? chunk : 1;
    size_t chunks = count / grain + (count % grain != 0);
    uint32_t workers = 0;
    if (chunks > 1 && fx_jobs_worker_count(j) != 0) {
        ensure_started(j);
        workers = fx_jobs_worker_count(j);
    }
    if (workers == 0) {
        for (size_t begin = 0; begin < count;) {
            size_t end = count - begin > grain ? begin + grain : count;
            fn(context, begin, end);
            begin = end;
        }
        return;
    }

    range r;
    r.fn = fn;
    r.context = context;
    r.count = count;
    r.grain = grain;
    r.chunks = chunks;
    atomic_init(&r.next, 0);

    /* The caller is one of the hands, so one helper fewer than chunks. */
    size_t wanted = chunks - 1 < workers ? chunks - 1 : workers;
    fx_jobs_handle helpers[MAX_HELPERS];
    range *self = &r;
    uint32_t made = spawn_many(j, range_helper, &self, sizeof self, (uint32_t)wanted, helpers);

    range_run(&r);
    /* The helpers hold a pointer to `r`: none may still be running. */
    for (uint32_t k = 0; k < made; k++) (void)fx_jobs_wait(j, helpers[k]);
}
