// SPDX-License-Identifier: BSL-1.0
// The C3 module against the C core. Run with `zig build test-c3 -Dc3c=<path to c3c>`.
module fluxion::foundation::jobs::tests;
import fluxion::foundation::jobs;
import std::core::test;
import std::atomic;

struct Add
{
	Atomic{long}* total;
	long amount;
}

fn void add(Add* a)
{
	a.total.add(a.amount);
}

struct Append
{
	int* log;
	Atomic{int}* at;
	int value;
}

fn void append(Append* a)
{
	a.log[a.at.add(1)] = a.value;
}

struct Cover
{
	Atomic{int}[] hits;
	Atomic{int} bad;
	usz grain;
}

fn void cover(Cover* c, usz begin, usz end)
{
	if (end <= begin || end - begin > c.grain) c.bad.add(1);
	for (usz i = begin; i < end; i++) c.hits[i].add(1);
}

fn jobs::Options mode(uint workers, bool thread_safe)
{
	jobs::Options o = jobs::default_options();
	o.workers = workers;
	o.flags = thread_safe ? jobs::THREAD_SAFE : 0;
	return o;
}

fn void spawn_wait_chain_fan_in() @test
{
	jobs::Options[*] modes = { mode(0, false), mode(0, true), mode(1, true), mode(3, true), mode(jobs::WORKERS_AUTO, true) };
	foreach (o : modes)
	{
		jobs::Jobs js = jobs::create(o)!!;
		defer js.destroy();

		Atomic{long} total;
		jobs::Handle one = js.spawn(&add, (Add){ &total, 7 })!!;
		js.wait(one)!!;
		assert(total.load() == 7 && js.is_done(one), "one job");
		assert(js.is_done(jobs::NONE), "no job is done");

		// A chain runs in order.
		int[50] log;
		Atomic{int} at;
		jobs::Handle last = jobs::NONE;
		for (int i = 0; i < 50; i++)
		{
			last = js.spawn_after({ last }, &append, (Append){ &log, &at, i })!!;
		}
		js.wait(last)!!;
		for (int i = 0; i < 50; i++) assert(log[i] == i, "chain order");

		// Fan-in: the join starts after every leaf.
		total.store(0);
		jobs::Handle[100] leaves;
		foreach (&h : leaves) *h = js.spawn(&add, (Add){ &total, 1 })!!;
		Atomic{long} seen;
		jobs::Handle join = js.spawn_after(&leaves, &add, (Add){ &seen, 1 })!!;
		js.wait(join)!!;
		foreach (h : leaves) assert(js.is_done(h), "a leaf done before the join");
		assert(total.load() == 100, "every leaf ran");

		// for_each covers every index once, in chunks of at most the grain.
		Atomic{int}[1003] hits;
		Cover c = { &hits, {}, 16 };
		js.for_each(hits.len, 16, &cover, &c);
		assert(c.bad.load() == 0, "chunk sizes");
		foreach (&h : hits) assert(h.load() == 1, "every index once");

		js.wait_all()!!;
		assert(js.pending() == 0, "nothing pending");
	}
}

fn void callers_run_the_jobs_without_workers() @test
{
	jobs::Jobs js = jobs::create(mode(0, false))!!;
	defer js.destroy();
	Atomic{long} total;
	for (int i = 0; i < 5; i++) js.spawn(&add, (Add){ &total, 1 })!!;
	assert(js.worker_count() == 0, "no workers");
	assert(js.pending() == 5 && total.load() == 0, "queued, not run");
	assert(js.run_one() && total.load() == 1, "run one");
	assert(js.run_up_to(2) == 2 && total.load() == 3, "run up to two");
	js.wait_all()!!;
	assert(total.load() == 5 && !js.run_one(), "wait_all ran the rest");
}

fn void capacity_is_a_hard_limit() @test
{
	jobs::Options o = mode(0, false);
	o.capacity = 4;
	jobs::Jobs js = jobs::create(o)!!;
	defer js.destroy();
	Atomic{long} total;
	for (int i = 0; i < 4; i++) js.spawn(&add, (Add){ &total, 1 })!!;
	test::@error(js.spawn(&add, (Add){ &total, 1 }), jobs::TOO_MANY_JOBS);
	js.wait_all()!!;
	js.spawn(&add, (Add){ &total, 1 })!!;
	js.wait_all()!!;
	assert(total.load() == 5, "the slots came back");
}

struct SelfWait
{
	jobs::Jobs* js;
	jobs::Handle* self;
	fault* result;
}

fn void wait_on_self(SelfWait* s)
{
	if (catch f = s.js.wait(*s.self)) *s.result = f;
}

fn void a_wait_on_itself_is_a_deadlock() @test
{
	jobs::Jobs js = jobs::create(mode(0, false))!!;
	defer js.destroy();
	jobs::Handle h;
	fault result;
	h = js.spawn(&wait_on_self, (SelfWait){ &js, &h, &result })!!;
	js.wait(h)!!;
	assert(result == jobs::DEADLOCK, "deadlock reported");
}

fn void oversized_payloads_are_refused() @test
{
	jobs::Jobs js = jobs::create(mode(0, false))!!;
	defer js.destroy();
	char[65] big;
	test::@error(js.spawn_raw((jobs::JobFn)&add, &big, big.len), jobs::INVALID_ARGUMENT);
}

fn void the_allocator_is_used() @test
{
	// A temp allocator: its memory is gone at the end of the pool, so the
	// scheduler must be destroyed inside it.
	@pool()
	{
		jobs::Jobs js = jobs::create(mode(2, true), tmem)!!;
		Atomic{long} total;
		for (int i = 0; i < 100; i++) js.spawn(&add, (Add){ &total, i })!!;
		js.wait_all()!!;
		assert(total.load() == 4950, "all ran");
		js.destroy();
	};
}
