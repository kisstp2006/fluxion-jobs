/* SPDX-License-Identifier: BSL-1.0 */

/* The C API from C: what it promises, both with workers and alone, and the
 * stress loops - many threads spawning, waiting and depending on each other
 * at once, with sleeping made likely (no spin) and unlikely (long spin).
 *
 *   fluxion-jobs-c-tests [rounds]   everything, stress rounds (default 3)
 *   built with FXJ_STRESS_ONLY      the stress loops alone (zig build stress) */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
# define _POSIX_C_SOURCE 200809L
#endif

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

static int failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond);   \
            failures++;                                                          \
        }                                                                        \
    } while (0)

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

__attribute__((unused)) static void stamp(void *payload) {
    stamp_job *s = (stamp_job *)payload;
    *s->at = atomic_fetch_add_explicit(s->clock, 1, memory_order_relaxed) + 1;
}

static fxj_jobs *make(uint32_t workers, uint32_t flags, uint32_t capacity, uint32_t edges, uint32_t spin_us) {
    fxj_options o;
    fxj_options_init(&o);
    o.workers = workers;
    o.flags = flags;
    o.capacity = capacity;
    o.edges = edges;
    o.spin_us = spin_us;
    fxj_jobs *j = NULL;
    fxj_status s = fxj_create(&o, &j);
    CHECK(s == FXJ_OK && j != NULL);
    return j;
}

/* ------------------------------------------------------------------------
 * The promises
 * ------------------------------------------------------------------------ */

#if !defined(FXJ_STRESS_ONLY)

static void test_basics(uint32_t workers, uint32_t flags) {
    fxj_jobs *j = make(workers, flags, 64, 64, 50);
    _Atomic uint32_t counter = 0;
    _Atomic uint32_t *p = &counter;
    fxj_handle h = 0;
    CHECK(fxj_spawn(j, add_one, &p, sizeof p, &h) == FXJ_OK);
    CHECK(h != FXJ_HANDLE_NONE);
    CHECK(fxj_wait(j, h) == FXJ_OK);
    CHECK(atomic_load(&counter) == 1);
    CHECK(fxj_is_done(j, h));
    CHECK(fxj_pending(j) == 0);
    CHECK(fxj_is_done(j, FXJ_HANDLE_NONE));
    CHECK(fxj_wait(j, FXJ_HANDLE_NONE) == FXJ_OK);

    /* A chain, in order, and a fan-in after all of it. */
    uint32_t at[100] = {0};
    _Atomic uint32_t clock = 0;
    fxj_handle prev = FXJ_HANDLE_NONE;
    for (int i = 0; i < 50; i++) {
        stamp_job s = {&clock, &at[i]};
        CHECK(fxj_spawn_after(j, &prev, 1, stamp, &s, sizeof s, &prev) == FXJ_OK);
    }
    CHECK(fxj_wait(j, prev) == FXJ_OK);
    for (int i = 0; i < 50; i++) CHECK(at[i] == (uint32_t)i + 1);

    fxj_handle leaves[40];
    for (int i = 0; i < 40; i++) {
        stamp_job s = {&clock, &at[50 + i]};
        CHECK(fxj_spawn(j, stamp, &s, sizeof s, &leaves[i]) == FXJ_OK);
    }
    stamp_job last = {&clock, &at[99]};
    fxj_handle join;
    CHECK(fxj_spawn_after(j, leaves, 40, stamp, &last, sizeof last, &join) == FXJ_OK);
    CHECK(fxj_wait(j, join) == FXJ_OK);
    CHECK(at[99] == 91);
    for (int i = 0; i < 40; i++) CHECK(fxj_is_done(j, leaves[i]));

    /* Bad arguments say so. */
    unsigned char big[FXJ_PAYLOAD_SIZE + 1] = {0};
    CHECK(fxj_spawn(j, add_one, big, sizeof big, &h) == FXJ_INVALID_ARGUMENT);
    CHECK(fxj_spawn(j, NULL, NULL, 0, &h) == FXJ_INVALID_ARGUMENT);

    CHECK(fxj_wait_all(j) == FXJ_OK);
    CHECK(fxj_pending(j) == 0);
    fxj_destroy(j);
}

static void test_alone(void) {
    fxj_jobs *j = make(0, 0, 3, 2, 0);
    CHECK(fxj_worker_count(j) == 0);
    _Atomic uint32_t counter = 0;
    _Atomic uint32_t *p = &counter;
    fxj_handle a, b, c, h;
    CHECK(fxj_spawn(j, add_one, &p, sizeof p, &a) == FXJ_OK);
    CHECK(fxj_spawn(j, add_one, &p, sizeof p, &b) == FXJ_OK);
    CHECK(fxj_spawn(j, add_one, &p, sizeof p, &c) == FXJ_OK);
    /* Spawned, not run; and full. */
    CHECK(atomic_load(&counter) == 0);
    CHECK(fxj_spawn(j, add_one, &p, sizeof p, &h) == FXJ_TOO_MANY_JOBS);
    CHECK(fxj_run_up_to(j, 2) == 2);
    CHECK(atomic_load(&counter) == 2);
    CHECK(fxj_pending(j) == 1);
    CHECK(fxj_run_one(j) == 1);
    CHECK(fxj_run_one(j) == 0);
    fxj_destroy(j);

    /* Three dependencies, two edges: refused, with the slot and the edges it
     * took given back, so two dependencies work after. */
    j = make(0, 0, 8, 2, 0);
    counter = 0;
    CHECK(fxj_spawn(j, add_one, &p, sizeof p, &a) == FXJ_OK);
    CHECK(fxj_spawn(j, add_one, &p, sizeof p, &b) == FXJ_OK);
    CHECK(fxj_spawn(j, add_one, &p, sizeof p, &c) == FXJ_OK);
    fxj_handle three[3] = {a, b, c};
    CHECK(fxj_spawn_after(j, three, 3, add_one, &p, sizeof p, &h) == FXJ_TOO_MANY_EDGES);
    CHECK(fxj_pending(j) == 3);
    CHECK(fxj_spawn_after(j, three, 2, add_one, &p, sizeof p, &h) == FXJ_OK);
    /* A dependency already done, and none, cost no edge. */
    fxj_handle done_ones[2] = {FXJ_HANDLE_NONE, FXJ_HANDLE_NONE};
    CHECK(fxj_run_one(j) == 1);
    done_ones[1] = a;
    CHECK(fxj_spawn_after(j, done_ones, 2, add_one, &p, sizeof p, NULL) == FXJ_OK);
    CHECK(fxj_wait(j, h) == FXJ_OK);
    CHECK(fxj_wait_all(j) == FXJ_OK);
    CHECK(atomic_load(&counter) == 5);

    /* The same dependency three times, two edges: refused and undone, the
     * newest attach first; twice works after. */
    CHECK(fxj_spawn(j, add_one, &p, sizeof p, &a) == FXJ_OK);
    fxj_handle same[3] = {a, a, a};
    CHECK(fxj_spawn_after(j, same, 3, add_one, &p, sizeof p, &h) == FXJ_TOO_MANY_EDGES);
    CHECK(fxj_spawn_after(j, same, 2, add_one, &p, sizeof p, &h) == FXJ_OK);
    CHECK(fxj_run_one(j) == 1);
    CHECK(fxj_is_done(j, a) && !fxj_is_done(j, h));
    CHECK(fxj_wait(j, h) == FXJ_OK);
    CHECK(atomic_load(&counter) == 7);

    /* What a job makes ready waits for the next run, one job at a time. */
    CHECK(fxj_spawn(j, add_one, &p, sizeof p, &a) == FXJ_OK);
    fxj_handle one[1] = {a};
    CHECK(fxj_spawn_after(j, one, 1, add_one, &p, sizeof p, &b) == FXJ_OK);
    CHECK(fxj_run_one(j) == 1);
    CHECK(!fxj_is_done(j, b) && fxj_pending(j) == 1);
    CHECK(fxj_run_one(j) == 1);
    CHECK(fxj_is_done(j, b) && fxj_pending(j) == 0);
    fxj_destroy(j);
}

typedef struct self_wait {
    fxj_jobs *jobs;
    fxj_handle *self;
    fxj_status *result;
} self_wait;

static void wait_on_self(void *payload) {
    self_wait *s = (self_wait *)payload;
    *s->result = fxj_wait(s->jobs, *s->self);
}

static void test_deadlock(void) {
    fxj_jobs *j = make(0, 0, 8, 8, 0);
    fxj_handle h;
    fxj_status result = FXJ_OK;
    self_wait s = {j, &h, &result};
    CHECK(fxj_spawn(j, wait_on_self, &s, sizeof s, &h) == FXJ_OK);
    CHECK(fxj_wait(j, h) == FXJ_OK);
    CHECK(result == FXJ_DEADLOCK);
    fxj_destroy(j);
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

static void check_for_each(fxj_jobs *j, size_t count, size_t grain) {
    _Atomic uint32_t *hits = (_Atomic uint32_t *)calloc(count ? count : 1, sizeof *hits);
    cover c = {hits, grain ? grain : 1, 0};
    fxj_for_each(j, count, grain, mark, &c);
    for (size_t i = 0; i < count; i++) CHECK(atomic_load(&hits[i]) == 1);
    CHECK(atomic_load(&c.bad) == 0);
    free((void *)hits);
}

static void test_for_each(uint32_t workers, uint32_t flags) {
    fxj_jobs *j = make(workers, flags, 256, 256, 50);
    check_for_each(j, 0, 7);
    check_for_each(j, 1, 7);
    check_for_each(j, 10000, 97);
    check_for_each(j, 10000, 0);
    check_for_each(j, 5, 100);
    check_for_each(j, 1000, 1);
    CHECK(fxj_pending(j) == 0);
    fxj_destroy(j);

    /* No slot free for a helper: the caller does it all. */
    j = make(workers, flags, 0, 0, 50);
    check_for_each(j, 1000, 3);
    fxj_destroy(j);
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
    fxj_options o;
    fxj_options_init(&o);
    o.workers = 2;
    o.allocator.alloc = count_alloc;
    o.allocator.free = count_free;
    o.allocator.context = &c;
    fxj_jobs *j = NULL;
    CHECK(fxj_create(&o, &j) == FXJ_OK);
    _Atomic uint32_t counter = 0;
    _Atomic uint32_t *p = &counter;
    for (int i = 0; i < 1000; i++) {
        fxj_status s;
        while ((s = fxj_spawn(j, add_one, &p, sizeof p, NULL)) == FXJ_TOO_MANY_JOBS) fxj_run_one(j);
        CHECK(s == FXJ_OK);
    }
    fxj_destroy(j); /* finishes them */
    CHECK(atomic_load(&counter) == 1000);
    CHECK(atomic_load(&c.allocs) == 1 && atomic_load(&c.frees) == 1);

    o.allocator.alloc = refuse;
    CHECK(fxj_create(&o, &j) == FXJ_OUT_OF_MEMORY);
    CHECK(j == NULL);
    CHECK(fxj_create(NULL, &j) == FXJ_INVALID_ARGUMENT);
}

#endif /* !FXJ_STRESS_ONLY */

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
    fxj_jobs *jobs;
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
    fxj_handle *handles;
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
        fxj_handle after[GRAPH_DEPS];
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
        fxj_status s;
        while ((s = fxj_spawn_after(g->jobs, after, n->dep_count, graph_run, &gj, sizeof gj, &sp->handles[i])) != FXJ_OK) {
            /* Full: help, then try again. */
            if (!fxj_run_one(g->jobs) && mine) fxj_wait(g->jobs, sp->handles[i - sp->step]);
        }
        /* Every so often, wait on something - often a job another thread
         * is running, sometimes one not yet ready. */
        if (rng(&sp->seed) % 16 == 0) fxj_wait(g->jobs, sp->handles[i]);
    }
}

static void stress_graph(uint32_t workers, uint32_t spin_us, uint32_t capacity, uint32_t seed) {
    enum { THREADS = 4 };
    fxj_jobs *j = make(workers, FXJ_THREAD_SAFE, capacity, capacity * 2, spin_us);
    graph g;
    g.jobs = j;
    g.nodes = (node *)calloc(GRAPH_JOBS, sizeof(node));
    atomic_init(&g.violations, 0);
    atomic_init(&g.ran, 0);
    fxj_handle *handles = (fxj_handle *)calloc(GRAPH_JOBS, sizeof(fxj_handle));
    spawner sp[THREADS];
    trampoline tr[THREADS];
    test_thread t[THREADS];
    for (uint32_t k = 0; k < THREADS; k++) {
        sp[k] = (spawner){&g, k, THREADS, handles, seed * 2654435761u + k + 1};
        tr[k] = (trampoline){spawn_share, &sp[k]};
        thread_run(&t[k], &tr[k]);
    }
    for (uint32_t k = 0; k < THREADS; k++) thread_join(t[k]);
    CHECK(fxj_wait_all(j) == FXJ_OK);
    CHECK(atomic_load(&g.ran) == GRAPH_JOBS);
    CHECK(atomic_load(&g.violations) == 0);
    CHECK(fxj_pending(j) == 0);
    for (uint32_t i = 0; i < GRAPH_JOBS; i++) CHECK(fxj_is_done(j, handles[i]));
    fxj_destroy(j);
    free(handles);
    free(g.nodes);
}

/* Jobs that spawn jobs and wait for them, and run fork-joins, from inside
 * workers, while outside threads do the same. */
typedef struct nest {
    fxj_jobs *jobs;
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
        fxj_for_each(n->jobs, 64, 4, nest_range, (void *)n->counter);
        return;
    }
    nest child = {n->jobs, n->counter, n->depth - 1};
    fxj_handle a, b;
    while (fxj_spawn(n->jobs, nested, &child, sizeof child, &a) != FXJ_OK) fxj_run_one(n->jobs);
    while (fxj_spawn(n->jobs, nested, &child, sizeof child, &b) != FXJ_OK) fxj_run_one(n->jobs);
    fxj_wait(n->jobs, b);
    fxj_wait(n->jobs, a);
}

typedef struct nest_outside {
    fxj_jobs *jobs;
    _Atomic uint32_t *counter;
} nest_outside;

static void nest_thread(void *arg) {
    nest_outside *o = (nest_outside *)arg;
    for (int r = 0; r < 4; r++) {
        nest n = {o->jobs, o->counter, 5};
        fxj_handle h;
        while (fxj_spawn(o->jobs, nested, &n, sizeof n, &h) != FXJ_OK) fxj_run_one(o->jobs);
        fxj_wait(o->jobs, h);
        fxj_for_each(o->jobs, 1000, 7, nest_range, (void *)o->counter);
    }
}

static void stress_nested(uint32_t workers, uint32_t spin_us) {
    enum { THREADS = 3 };
    fxj_jobs *j = make(workers, FXJ_THREAD_SAFE, 512, 512, spin_us);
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
    CHECK(atomic_load(&counter) == THREADS * 4u * (32u * 64u + 1000u));
    CHECK(fxj_pending(j) == 0);
    fxj_destroy(j);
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
    fxj_jobs *jobs;
    fxj_handle *handles;
    uint32_t count;
} waiter_arg;

static void wait_all_handles(void *arg) {
    waiter_arg *w = (waiter_arg *)arg;
    for (uint32_t k = 0; k < w->count; k++) fxj_wait(w->jobs, w->handles[k]);
}

static void stress_waiters(uint32_t workers, uint32_t spin_us) {
    enum { THREADS = 6, JOBS = 4 };
    fxj_jobs *j = make(workers, FXJ_THREAD_SAFE, 64, 64, spin_us);
    _Atomic uint32_t gate = 0;
    slow s = {&gate};
    fxj_handle h[JOBS];
    for (int k = 0; k < JOBS; k++) CHECK(fxj_spawn(j, wait_for_gate, &s, sizeof s, &h[k]) == FXJ_OK);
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
    for (int k = 0; k < JOBS; k++) CHECK(fxj_is_done(j, h[k]));
    fxj_destroy(j);
}

/* Made, used a little and torn down, over and over: the workers must start
 * and stop cleanly whatever they were doing. */
static void stress_lifecycle(uint32_t spin_us) {
    for (int r = 0; r < 40; r++) {
        fxj_jobs *j = make(1 + r % 4, FXJ_THREAD_SAFE, 128, 128, spin_us);
        _Atomic uint32_t counter = 0;
        _Atomic uint32_t *p = &counter;
        uint32_t n = (uint32_t)(r * 7 % 100);
        for (uint32_t k = 0; k < n; k++) {
            while (fxj_spawn(j, add_one, &p, sizeof p, NULL) != FXJ_OK) fxj_run_one(j);
        }
        fxj_destroy(j);
        CHECK(atomic_load(&counter) == n);
    }
}

/* One slot, spawned and waited for over and over: a job seen done must
 * have its slot free for the next spawn, whichever thread finished it. */
static void stress_one_slot(uint32_t workers, uint32_t spin_us) {
    fxj_jobs *j = make(workers, FXJ_THREAD_SAFE, 1, 1, spin_us);
    _Atomic uint32_t counter = 0;
    _Atomic uint32_t *p = &counter;
    for (int k = 0; k < 2000; k++) {
        fxj_handle h;
        fxj_status s = fxj_spawn(j, add_one, &p, sizeof p, &h);
        CHECK(s == FXJ_OK);
        if (s != FXJ_OK) break;
        fxj_wait(j, h);
    }
    CHECK(atomic_load(&counter) == 2000);
    fxj_destroy(j);
}

static void stress(int rounds) {
    uint32_t cores = fxj_cpu_count();
    uint32_t many = cores > 2 ? cores - 1 : 2;
    for (int r = 0; r < rounds && failures == 0; r++) {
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
    CHECK(fxj_abi_version() == FXJ_ABI_VERSION);
#if !defined(FXJ_STRESS_ONLY)
    CHECK(fxj_cpu_count() >= 1);
    test_basics(0, 0);
    test_basics(0, FXJ_THREAD_SAFE);
    test_basics(2, FXJ_THREAD_SAFE);
    test_basics(FXJ_WORKERS_AUTO, FXJ_THREAD_SAFE);
    test_alone();
    test_deadlock();
    test_for_each(0, 0);
    test_for_each(3, FXJ_THREAD_SAFE);
    test_for_each(FXJ_WORKERS_AUTO, FXJ_THREAD_SAFE);
    test_allocator();
#endif
    if (fxj_threads_available()) stress(rounds);
    if (failures) {
        fprintf(stderr, "%d failed\n", failures);
        return 1;
    }
    printf("fluxion-jobs C tests: ok (%d stress rounds)\n", rounds);
    return 0;
}
