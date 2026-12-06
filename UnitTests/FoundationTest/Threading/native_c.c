/* SPDX-License-Identifier: BSL-1.0 */

/* The C API from C: what it promises, both with workers and alone, and the
 * stress loops - many threads spawning, waiting and depending on each other
 * at once, with sleeping made likely (no spin) and unlikely (long spin).
 *
 *   fluxion-jobs-c-tests [rounds]   everything, stress rounds (default 3)
 *   built with FX_JOBS_STRESS_ONLY      the stress loops alone (zig build stress) */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
# define _POSIX_C_SOURCE 200809L
#endif

#include "fluxion_test.h"
#include "fluxion_jobs.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
# define WIN32_LEAN_AND_MEAN
# include <windows.h>
typedef HANDLE test_thread;
typedef struct { void (*fn)(void *); void *arg; } trampoline;
static DWORD WINAPI thread_entry(LPVOID p) {
    trampoline *t = (trampoline *)p;
    t->fn(t->arg);
    return 0;
}
static void thread_run(test_thread *t, trampoline *tr) { *t = CreateThread(NULL, 0, thread_entry, tr, 0, NULL); }
static void thread_join(test_thread t) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}
#else
# include <pthread.h>
# include <time.h>
typedef pthread_t test_thread;
typedef struct { void (*fn)(void *); void *arg; } trampoline;
static void *thread_entry(void *p) {
    trampoline *t = (trampoline *)p;
    t->fn(t->arg);
    return NULL;
}
static void thread_run(test_thread *t, trampoline *tr) { pthread_create(t, NULL, thread_entry, tr); }
static void thread_join(test_thread t) { pthread_join(t, NULL); }
#endif

/* ------------------------------------------------------------------------
 * Jobs
 * ------------------------------------------------------------------------ */

static void add_one(void *payload) {
    _Atomic uint32_t *counter = *(_Atomic uint32_t **)payload;
    atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
}

typedef struct stamp_job {
    _Atomic uint32_t *clock;
    uint32_t *at;
} stamp_job;

FX_MAYBE_UNUSED static void stamp(void *payload) {
    stamp_job *s = (stamp_job *)payload;
    *s->at = atomic_fetch_add_explicit(s->clock, 1, memory_order_relaxed) + 1;
}

static fx_jobs_jobs *make(uint32_t workers, uint32_t flags, uint32_t capacity, uint32_t edges, uint32_t spin_us) {
    fx_jobs_options o;
    fx_jobs_options_init(&o);
    o.workers = workers;
    o.flags = flags;
    o.capacity = capacity;
    o.edges = edges;
    o.spin_us = spin_us;
    fx_jobs_jobs *j = NULL;
    fx_jobs_status s = fx_jobs_create(&o, &j);
    FX_CHECK(s == FX_JOBS_OK && j != NULL);
    return j;
}

/* ------------------------------------------------------------------------
 * The promises
 * ------------------------------------------------------------------------ */

#if !defined(FX_JOBS_STRESS_ONLY)

static void test_basics(uint32_t workers, uint32_t flags) {
    fx_jobs_jobs *j = make(workers, flags, 64, 64, 50);
    _Atomic uint32_t counter = 0;
    _Atomic uint32_t *p = &counter;
    fx_jobs_handle h = 0;
    FX_CHECK(fx_jobs_spawn(j, add_one, &p, sizeof p, &h) == FX_JOBS_OK);
    FX_CHECK(h != FX_JOBS_HANDLE_NONE);
    FX_CHECK(fx_jobs_wait(j, h) == FX_JOBS_OK);
    FX_CHECK(atomic_load(&counter) == 1);
    FX_CHECK(fx_jobs_is_done(j, h));
    FX_CHECK(fx_jobs_pending(j) == 0);
    FX_CHECK(fx_jobs_is_done(j, FX_JOBS_HANDLE_NONE));
    FX_CHECK(fx_jobs_wait(j, FX_JOBS_HANDLE_NONE) == FX_JOBS_OK);

    /* A chain, in order, and a fan-in after all of it. */
    uint32_t at[100] = {0};
    _Atomic uint32_t clock = 0;
    fx_jobs_handle prev = FX_JOBS_HANDLE_NONE;
    for (int i = 0; i < 50; i++) {
        stamp_job s = {&clock, &at[i]};
        FX_CHECK(fx_jobs_spawn_after(j, &prev, 1, stamp, &s, sizeof s, &prev) == FX_JOBS_OK);
    }
    FX_CHECK(fx_jobs_wait(j, prev) == FX_JOBS_OK);
    for (int i = 0; i < 50; i++) FX_CHECK(at[i] == (uint32_t)i + 1);

    fx_jobs_handle leaves[40];
    for (int i = 0; i < 40; i++) {
        stamp_job s = {&clock, &at[50 + i]};
        FX_CHECK(fx_jobs_spawn(j, stamp, &s, sizeof s, &leaves[i]) == FX_JOBS_OK);
    }
    stamp_job last = {&clock, &at[99]};
    fx_jobs_handle join;
    FX_CHECK(fx_jobs_spawn_after(j, leaves, 40, stamp, &last, sizeof last, &join) == FX_JOBS_OK);
    FX_CHECK(fx_jobs_wait(j, join) == FX_JOBS_OK);
    FX_CHECK(at[99] == 91);
    for (int i = 0; i < 40; i++) FX_CHECK(fx_jobs_is_done(j, leaves[i]));

    /* Bad arguments say so. */
    unsigned char big[FX_JOBS_PAYLOAD_SIZE + 1] = {0};
    FX_CHECK(fx_jobs_spawn(j, add_one, big, sizeof big, &h) == FX_JOBS_INVALID_ARGUMENT);
    FX_CHECK(fx_jobs_spawn(j, NULL, NULL, 0, &h) == FX_JOBS_INVALID_ARGUMENT);

    FX_CHECK(fx_jobs_wait_all(j) == FX_JOBS_OK);
    FX_CHECK(fx_jobs_pending(j) == 0);
    fx_jobs_destroy(j);
}

static void test_alone(void) {
    fx_jobs_jobs *j = make(0, 0, 3, 2, 0);
    FX_CHECK(fx_jobs_worker_count(j) == 0);
    _Atomic uint32_t counter = 0;
    _Atomic uint32_t *p = &counter;
    fx_jobs_handle a, b, c, h;
    FX_CHECK(fx_jobs_spawn(j, add_one, &p, sizeof p, &a) == FX_JOBS_OK);
    FX_CHECK(fx_jobs_spawn(j, add_one, &p, sizeof p, &b) == FX_JOBS_OK);
    FX_CHECK(fx_jobs_spawn(j, add_one, &p, sizeof p, &c) == FX_JOBS_OK);
    /* Spawned, not run; and full. */
    FX_CHECK(atomic_load(&counter) == 0);
    FX_CHECK(fx_jobs_spawn(j, add_one, &p, sizeof p, &h) == FX_JOBS_TOO_MANY_JOBS);
    FX_CHECK(fx_jobs_run_up_to(j, 2) == 2);
    FX_CHECK(atomic_load(&counter) == 2);
    FX_CHECK(fx_jobs_pending(j) == 1);
    FX_CHECK(fx_jobs_run_one(j) == 1);
    FX_CHECK(fx_jobs_run_one(j) == 0);
    fx_jobs_destroy(j);

    /* Three dependencies, two edges: refused, with the slot and the edges it
     * took given back, so two dependencies work after. */
    j = make(0, 0, 8, 2, 0);
    counter = 0;
    FX_CHECK(fx_jobs_spawn(j, add_one, &p, sizeof p, &a) == FX_JOBS_OK);
    FX_CHECK(fx_jobs_spawn(j, add_one, &p, sizeof p, &b) == FX_JOBS_OK);
    FX_CHECK(fx_jobs_spawn(j, add_one, &p, sizeof p, &c) == FX_JOBS_OK);
    fx_jobs_handle three[3] = {a, b, c};
    FX_CHECK(fx_jobs_spawn_after(j, three, 3, add_one, &p, sizeof p, &h) == FX_JOBS_TOO_MANY_EDGES);
    FX_CHECK(fx_jobs_pending(j) == 3);
    FX_CHECK(fx_jobs_spawn_after(j, three, 2, add_one, &p, sizeof p, &h) == FX_JOBS_OK);
    /* A dependency already done, and none, cost no edge. */
    fx_jobs_handle done_ones[2] = {FX_JOBS_HANDLE_NONE, FX_JOBS_HANDLE_NONE};
    FX_CHECK(fx_jobs_run_one(j) == 1);
    done_ones[1] = a;
    FX_CHECK(fx_jobs_spawn_after(j, done_ones, 2, add_one, &p, sizeof p, NULL) == FX_JOBS_OK);
    FX_CHECK(fx_jobs_wait(j, h) == FX_JOBS_OK);
    FX_CHECK(fx_jobs_wait_all(j) == FX_JOBS_OK);
    FX_CHECK(atomic_load(&counter) == 5);

    /* The same dependency three times, two edges: refused and undone, the
     * newest attach first; twice works after. */
    FX_CHECK(fx_jobs_spawn(j, add_one, &p, sizeof p, &a) == FX_JOBS_OK);
    fx_jobs_handle same[3] = {a, a, a};
    FX_CHECK(fx_jobs_spawn_after(j, same, 3, add_one, &p, sizeof p, &h) == FX_JOBS_TOO_MANY_EDGES);
    FX_CHECK(fx_jobs_spawn_after(j, same, 2, add_one, &p, sizeof p, &h) == FX_JOBS_OK);
    FX_CHECK(fx_jobs_run_one(j) == 1);
    FX_CHECK(fx_jobs_is_done(j, a) && !fx_jobs_is_done(j, h));
    FX_CHECK(fx_jobs_wait(j, h) == FX_JOBS_OK);
    FX_CHECK(atomic_load(&counter) == 7);

    /* What a job makes ready waits for the next run, one job at a time. */
    FX_CHECK(fx_jobs_spawn(j, add_one, &p, sizeof p, &a) == FX_JOBS_OK);
    fx_jobs_handle one[1] = {a};
    FX_CHECK(fx_jobs_spawn_after(j, one, 1, add_one, &p, sizeof p, &b) == FX_JOBS_OK);
    FX_CHECK(fx_jobs_run_one(j) == 1);
    FX_CHECK(!fx_jobs_is_done(j, b) && fx_jobs_pending(j) == 1);
    FX_CHECK(fx_jobs_run_one(j) == 1);
    FX_CHECK(fx_jobs_is_done(j, b) && fx_jobs_pending(j) == 0);
    fx_jobs_destroy(j);
}

typedef struct self_wait {
    fx_jobs_jobs *jobs;
    fx_jobs_handle *self;
    fx_jobs_status *result;
} self_wait;

static void wait_on_self(void *payload) {
    self_wait *s = (self_wait *)payload;
    *s->result = fx_jobs_wait(s->jobs, *s->self);
}

static void test_deadlock(void) {
    fx_jobs_jobs *j = make(0, 0, 8, 8, 0);
    fx_jobs_handle h;
    fx_jobs_status result = FX_JOBS_OK;
    self_wait s = {j, &h, &result};
    FX_CHECK(fx_jobs_spawn(j, wait_on_self, &s, sizeof s, &h) == FX_JOBS_OK);
    FX_CHECK(fx_jobs_wait(j, h) == FX_JOBS_OK);
    FX_CHECK(result == FX_JOBS_DEADLOCK);
    fx_jobs_destroy(j);
}

typedef struct cover {
    _Atomic uint32_t *hits;
    size_t grain;
    _Atomic uint32_t bad;
} cover;

static void mark(void *context, size_t begin, size_t end) {
    cover *c = (cover *)context;
    if (end <= begin || end - begin > c->grain) atomic_fetch_add(&c->bad, 1);
    for (size_t i = begin; i < end; i++) atomic_fetch_add_explicit(&c->hits[i], 1, memory_order_relaxed);
}

static void check_for_each(fx_jobs_jobs *j, size_t count, size_t grain) {
    _Atomic uint32_t *hits = (_Atomic uint32_t *)calloc(count ? count : 1, sizeof *hits);
    cover c = {hits, grain ? grain : 1, 0};
    fx_jobs_for_each(j, count, grain, mark, &c);
    for (size_t i = 0; i < count; i++) FX_CHECK(atomic_load(&hits[i]) == 1);
    FX_CHECK(atomic_load(&c.bad) == 0);
    free((void *)hits);
}

static void test_for_each(uint32_t workers, uint32_t flags) {
    fx_jobs_jobs *j = make(workers, flags, 256, 256, 50);
    check_for_each(j, 0, 7);
    check_for_each(j, 1, 7);
    check_for_each(j, 10000, 97);
    check_for_each(j, 10000, 0);
    check_for_each(j, 5, 100);
    check_for_each(j, 1000, 1);
    FX_CHECK(fx_jobs_pending(j) == 0);
    fx_jobs_destroy(j);

    /* No slot free for a helper: the caller does it all. */
    j = make(workers, flags, 0, 0, 50);
    check_for_each(j, 1000, 3);
    fx_jobs_destroy(j);
}

typedef struct counting {
    _Atomic int allocs;
    _Atomic int frees;
} counting;

static void *count_alloc(void *ctx, size_t size, size_t alignment) {
    counting *c = (counting *)ctx;
    atomic_fetch_add(&c->allocs, 1);
    void *p = NULL;
#if defined(_WIN32)
    p = _aligned_malloc(size, alignment);
#else
    if (posix_memalign(&p, alignment, size) != 0) p = NULL;
#endif
    return p;
}

static void count_free(void *ctx, void *memory, size_t size, size_t alignment) {
    (void)size;
    (void)alignment;
    counting *c = (counting *)ctx;
    atomic_fetch_add(&c->frees, 1);
#if defined(_WIN32)
    _aligned_free(memory);
#else
    free(memory);
#endif
}

static void *refuse(void *ctx, size_t size, size_t alignment) {
    (void)ctx;
    (void)size;
    (void)alignment;
    return NULL;
}

static void test_allocator(void) {
    counting c = {0, 0};
    fx_jobs_options o;
    fx_jobs_options_init(&o);
    o.workers = 2;
    o.allocator.alloc = count_alloc;
    o.allocator.free = count_free;
    o.allocator.context = &c;
    fx_jobs_jobs *j = NULL;
    FX_CHECK(fx_jobs_create(&o, &j) == FX_JOBS_OK);
    _Atomic uint32_t counter = 0;
    _Atomic uint32_t *p = &counter;
    for (int i = 0; i < 1000; i++) {
        fx_jobs_status s;
        while ((s = fx_jobs_spawn(j, add_one, &p, sizeof p, NULL)) == FX_JOBS_TOO_MANY_JOBS) fx_jobs_run_one(j);
        FX_CHECK(s == FX_JOBS_OK);
    }
    fx_jobs_destroy(j); /* finishes them */
    FX_CHECK(atomic_load(&counter) == 1000);
    FX_CHECK(atomic_load(&c.allocs) == 1 && atomic_load(&c.frees) == 1);

    o.allocator.alloc = refuse;
    FX_CHECK(fx_jobs_create(&o, &j) == FX_JOBS_OUT_OF_MEMORY);
    FX_CHECK(j == NULL);
    FX_CHECK(fx_jobs_create(NULL, &j) == FX_JOBS_INVALID_ARGUMENT);
}

#endif /* !FX_JOBS_STRESS_ONLY */

/* ------------------------------------------------------------------------
 * Stress
 * ------------------------------------------------------------------------ */

/* A random dependency graph, spawned from several threads at once: every
 * job checks that everything it was spawned after has run. */
#define GRAPH_JOBS 3000
#define GRAPH_DEPS 4

typedef struct node {
    _Atomic uint32_t done;
    uint32_t deps[GRAPH_DEPS];
    uint32_t dep_count;
} node;

typedef struct graph {
    fx_jobs_jobs *jobs;
    node *nodes;
    _Atomic uint32_t violations;
    _Atomic uint32_t ran;
} graph;

typedef struct graph_job {
    graph *g;
    uint32_t index;
} graph_job;

static void graph_run(void *payload) {
    graph_job *gj = (graph_job *)payload;
    node *n = &gj->g->nodes[gj->index];
    for (uint32_t k = 0; k < n->dep_count; k++) {
        if (!atomic_load_explicit(&gj->g->nodes[n->deps[k]].done, memory_order_acquire)) atomic_fetch_add(&gj->g->violations, 1);
    }
    if (atomic_exchange_explicit(&n->done, 1, memory_order_release)) atomic_fetch_add(&gj->g->violations, 1);
    atomic_fetch_add_explicit(&gj->g->ran, 1, memory_order_relaxed);
}

typedef struct spawner {
    graph *g;
    uint32_t first, step;
    fx_jobs_handle *handles;
    uint32_t seed;
} spawner;

static uint32_t rng(uint32_t *s) {
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

/* Thread `first` of `step` spawns jobs first, first+step, ...; each depends
 * on up to four earlier jobs from its own share (so their handles exist). */
static void spawn_share(void *arg) {
    spawner *sp = (spawner *)arg;
    graph *g = sp->g;
    for (uint32_t i = sp->first; i < GRAPH_JOBS; i += sp->step) {
        node *n = &g->nodes[i];
        fx_jobs_handle after[GRAPH_DEPS];
        n->dep_count = 0;
        uint32_t mine = (i - sp->first) / sp->step;
        if (mine) {
            uint32_t want = rng(&sp->seed) % (GRAPH_DEPS + 1);
            for (uint32_t k = 0; k < want; k++) {
                uint32_t back = 1 + rng(&sp->seed) % (mine < 64 ? mine : 64);
                uint32_t d = i - back * sp->step;
                n->deps[n->dep_count] = d;
                after[n->dep_count++] = sp->handles[d];
            }
        }
        graph_job gj = {g, i};
        fx_jobs_status s;
        while ((s = fx_jobs_spawn_after(g->jobs, after, n->dep_count, graph_run, &gj, sizeof gj, &sp->handles[i])) != FX_JOBS_OK) {
            /* Full: help, then try again. */
            if (!fx_jobs_run_one(g->jobs) && mine) fx_jobs_wait(g->jobs, sp->handles[i - sp->step]);
        }
        /* Every so often, wait on something - often a job another thread
         * is running, sometimes one not yet ready. */
        if (rng(&sp->seed) % 16 == 0) fx_jobs_wait(g->jobs, sp->handles[i]);
    }
}

static void stress_graph(uint32_t workers, uint32_t spin_us, uint32_t capacity, uint32_t seed) {
    enum { THREADS = 4 };
    fx_jobs_jobs *j = make(workers, FX_JOBS_THREAD_SAFE, capacity, capacity * 2, spin_us);
    graph g;
    g.jobs = j;
    g.nodes = (node *)calloc(GRAPH_JOBS, sizeof(node));
    atomic_init(&g.violations, 0);
    atomic_init(&g.ran, 0);
    fx_jobs_handle *handles = (fx_jobs_handle *)calloc(GRAPH_JOBS, sizeof(fx_jobs_handle));
    spawner sp[THREADS];
    trampoline tr[THREADS];
    test_thread t[THREADS];
    for (uint32_t k = 0; k < THREADS; k++) {
        sp[k] = (spawner){&g, k, THREADS, handles, seed * 2654435761u + k + 1};
        tr[k] = (trampoline){spawn_share, &sp[k]};
        thread_run(&t[k], &tr[k]);
    }
    for (uint32_t k = 0; k < THREADS; k++) thread_join(t[k]);
    FX_CHECK(fx_jobs_wait_all(j) == FX_JOBS_OK);
    FX_CHECK(atomic_load(&g.ran) == GRAPH_JOBS);
    FX_CHECK(atomic_load(&g.violations) == 0);
    FX_CHECK(fx_jobs_pending(j) == 0);
    for (uint32_t i = 0; i < GRAPH_JOBS; i++) FX_CHECK(fx_jobs_is_done(j, handles[i]));
    fx_jobs_destroy(j);
    free(handles);
    free(g.nodes);
}

/* Jobs that spawn jobs and wait for them, and run fork-joins, from inside
 * workers, while outside threads do the same. */
typedef struct nest {
    fx_jobs_jobs *jobs;
    _Atomic uint32_t *counter;
    uint32_t depth;
} nest;

static void nest_range(void *context, size_t begin, size_t end) {
    _Atomic uint32_t *counter = (_Atomic uint32_t *)context;
    atomic_fetch_add_explicit(counter, (uint32_t)(end - begin), memory_order_relaxed);
}

static void nested(void *payload) {
    nest *n = (nest *)payload;
    if (n->depth == 0) {
        fx_jobs_for_each(n->jobs, 64, 4, nest_range, (void *)n->counter);
        return;
    }
    nest child = {n->jobs, n->counter, n->depth - 1};
    fx_jobs_handle a, b;
    while (fx_jobs_spawn(n->jobs, nested, &child, sizeof child, &a) != FX_JOBS_OK) fx_jobs_run_one(n->jobs);
    while (fx_jobs_spawn(n->jobs, nested, &child, sizeof child, &b) != FX_JOBS_OK) fx_jobs_run_one(n->jobs);
    fx_jobs_wait(n->jobs, b);
    fx_jobs_wait(n->jobs, a);
}

typedef struct nest_outside {
    fx_jobs_jobs *jobs;
    _Atomic uint32_t *counter;
} nest_outside;

static void nest_thread(void *arg) {
    nest_outside *o = (nest_outside *)arg;
    for (int r = 0; r < 4; r++) {
        nest n = {o->jobs, o->counter, 5};
        fx_jobs_handle h;
        while (fx_jobs_spawn(o->jobs, nested, &n, sizeof n, &h) != FX_JOBS_OK) fx_jobs_run_one(o->jobs);
        fx_jobs_wait(o->jobs, h);
        fx_jobs_for_each(o->jobs, 1000, 7, nest_range, (void *)o->counter);
    }
}

static void stress_nested(uint32_t workers, uint32_t spin_us) {
    enum { THREADS = 3 };
    fx_jobs_jobs *j = make(workers, FX_JOBS_THREAD_SAFE, 512, 512, spin_us);
    _Atomic uint32_t counter = 0;
    nest_outside o = {j, &counter};
    trampoline tr[THREADS];
    test_thread t[THREADS];
    for (int k = 0; k < THREADS; k++) {
        tr[k] = (trampoline){nest_thread, &o};
        thread_run(&t[k], &tr[k]);
    }
    for (int k = 0; k < THREADS; k++) thread_join(t[k]);
    /* Each outside thread: 4 rounds of (32 leaves x 64) + 1000. */
    FX_CHECK(atomic_load(&counter) == THREADS * 4u * (32u * 64u + 1000u));
    FX_CHECK(fx_jobs_pending(j) == 0);
    fx_jobs_destroy(j);
}

/* Many threads waiting on the same few jobs, which finish while they sleep. */
typedef struct slow {
    _Atomic uint32_t *gate;
} slow;

static void wait_for_gate(void *payload) {
    slow *s = (slow *)payload;
    while (!atomic_load_explicit(s->gate, memory_order_acquire)) {
    }
}

typedef struct waiter_arg {
    fx_jobs_jobs *jobs;
    fx_jobs_handle *handles;
    uint32_t count;
} waiter_arg;

static void wait_all_handles(void *arg) {
    waiter_arg *w = (waiter_arg *)arg;
    for (uint32_t k = 0; k < w->count; k++) fx_jobs_wait(w->jobs, w->handles[k]);
}

static void stress_waiters(uint32_t workers, uint32_t spin_us) {
    enum { THREADS = 6, JOBS = 4 };
    fx_jobs_jobs *j = make(workers, FX_JOBS_THREAD_SAFE, 64, 64, spin_us);
    _Atomic uint32_t gate = 0;
    slow s = {&gate};
    fx_jobs_handle h[JOBS];
    for (int k = 0; k < JOBS; k++) FX_CHECK(fx_jobs_spawn(j, wait_for_gate, &s, sizeof s, &h[k]) == FX_JOBS_OK);
    waiter_arg w = {j, h, JOBS};
    trampoline tr[THREADS];
    test_thread t[THREADS];
    for (int k = 0; k < THREADS; k++) {
        tr[k] = (trampoline){wait_all_handles, &w};
        thread_run(&t[k], &tr[k]);
    }
    /* Let them all go to sleep - or be stuck running a gate job. */
#if defined(_WIN32)
    Sleep(2);
#else
    { struct timespec ts = {0, 2000000}; nanosleep(&ts, NULL); }
#endif
    atomic_store_explicit(&gate, 1, memory_order_release);
    for (int k = 0; k < THREADS; k++) thread_join(t[k]);
    for (int k = 0; k < JOBS; k++) FX_CHECK(fx_jobs_is_done(j, h[k]));
    fx_jobs_destroy(j);
}

/* Made, used a little and torn down, over and over: the workers must start
 * and stop cleanly whatever they were doing. */
static void stress_lifecycle(uint32_t spin_us) {
    for (int r = 0; r < 40; r++) {
        fx_jobs_jobs *j = make(1 + r % 4, FX_JOBS_THREAD_SAFE, 128, 128, spin_us);
        _Atomic uint32_t counter = 0;
        _Atomic uint32_t *p = &counter;
        uint32_t n = (uint32_t)(r * 7 % 100);
        for (uint32_t k = 0; k < n; k++) {
            while (fx_jobs_spawn(j, add_one, &p, sizeof p, NULL) != FX_JOBS_OK) fx_jobs_run_one(j);
        }
        fx_jobs_destroy(j);
        FX_CHECK(atomic_load(&counter) == n);
    }
}

/* One slot, spawned and waited for over and over: a job seen done must
 * have its slot free for the next spawn, whichever thread finished it. */
static void stress_one_slot(uint32_t workers, uint32_t spin_us) {
    fx_jobs_jobs *j = make(workers, FX_JOBS_THREAD_SAFE, 1, 1, spin_us);
    _Atomic uint32_t counter = 0;
    _Atomic uint32_t *p = &counter;
    for (int k = 0; k < 2000; k++) {
        fx_jobs_handle h;
        fx_jobs_status s = fx_jobs_spawn(j, add_one, &p, sizeof p, &h);
        FX_CHECK(s == FX_JOBS_OK);
        if (s != FX_JOBS_OK) break;
        fx_jobs_wait(j, h);
    }
    FX_CHECK(atomic_load(&counter) == 2000);
    fx_jobs_destroy(j);
}

static void stress(int rounds) {
    uint32_t cores = fx_jobs_cpu_count();
    uint32_t many = cores > 2 ? cores - 1 : 2;
    for (int r = 0; r < rounds && fx_test_failures == 0; r++) {
        uint32_t seed = (uint32_t)r + 1;
        /* No spin: every idle moment is a sleep, every finish may wake. */
        stress_graph(many, 0, 256, seed);
        stress_graph(1, 0, 64, seed + 100);
        stress_graph(0, 0, 128, seed + 200);   /* outside threads only */
        stress_graph(many, 50, 4096, seed + 300);
        stress_graph(cores * 2, 0, 32, seed + 400); /* more workers than cores, few slots */
        stress_nested(many, 0);
        stress_nested(2, 50);
        stress_nested(0, 0);
        stress_waiters(2, 0);
        stress_waiters(0, 0);
        stress_waiters(many, 20);
        stress_lifecycle(r % 2 ? 0 : 20);
        stress_one_slot(many, 50);
        stress_one_slot(1, 0);
    }
}

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 3;
    if (rounds < 1) rounds = 1;
    FX_CHECK(fx_jobs_abi_version() == FX_JOBS_ABI_VERSION);
#if !defined(FX_JOBS_STRESS_ONLY)
    FX_CHECK(fx_jobs_cpu_count() >= 1);
    test_basics(0, 0);
    test_basics(0, FX_JOBS_THREAD_SAFE);
    test_basics(2, FX_JOBS_THREAD_SAFE);
    test_basics(FX_JOBS_WORKERS_AUTO, FX_JOBS_THREAD_SAFE);
    test_alone();
    test_deadlock();
    test_for_each(0, 0);
    test_for_each(3, FX_JOBS_THREAD_SAFE);
    test_for_each(FX_JOBS_WORKERS_AUTO, FX_JOBS_THREAD_SAFE);
    test_allocator();
#endif
    if (fx_jobs_threads_available()) stress(rounds);
    printf("fluxion-jobs C tests: %d stress rounds\n", rounds);
    return fx_test_result("fluxion-jobs C tests");
}
