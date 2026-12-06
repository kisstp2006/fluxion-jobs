// SPDX-License-Identifier: BSL-1.0
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using Fluxion.Jobs;

int failures = 0;

void Step(string what) { if (Environment.GetEnvironmentVariable("FX_JOBS_TRACE") != null) Console.Error.WriteLine(what); }

void True(bool condition, string what)
{
    if (condition) return;
    Console.Error.WriteLine($"failed: {what}");
    failures++;
}

JobSchedulerOptions[] modes =
[
    new() { Workers = 0, ThreadSafe = false },
    new() { Workers = 0 },
    new() { Workers = 1 },
    new() { Workers = 3 },
    new(),
];

True(JobScheduler.CpuCount >= 1, "a CPU");

foreach (var mode in modes)
{
    string name = $"workers {mode.Workers?.ToString() ?? "auto"}, thread-safe {mode.ThreadSafe}";
    using var jobs = new JobScheduler(mode);

    // Spawn and wait.
    Step("Spawn and wait.");
    int ran = 0;
    var one = jobs.Spawn(() => Interlocked.Increment(ref ran));
    jobs.Wait(one);
    True(ran == 1 && jobs.IsDone(one), $"{name}: one job");
    True(jobs.IsDone(JobHandle.None), $"{name}: no job is done");

    // A chain runs in order.
    Step($"{name}: chain");
    var order = new List<int>();
    var last = JobHandle.None;
    for (int i = 0; i < 50; i++)
    {
        int k = i;
        last = jobs.Spawn(() => { lock (order) order.Add(k); }, last);
    }
    jobs.Wait(last);
    True(order.SequenceEqual(Enumerable.Range(0, 50)), $"{name}: chain order");

    // Fan-in: the join sees every leaf.
    Step("Fan-in: the join sees every leaf.");
    int leaves = 0;
    var leafHandles = new JobHandle[100];
    for (int i = 0; i < leafHandles.Length; i++) leafHandles[i] = jobs.Spawn(() => Interlocked.Increment(ref leaves));
    int seen = -1;
    var join = jobs.Spawn(() => seen = Volatile.Read(ref leaves), leafHandles);
    jobs.Wait(join);
    True(seen == 100, $"{name}: fan-in saw {seen}");

    // ForEach covers every index once, in chunks of at most the grain.
    Step("ForEach covers every index once, in chunks of at most the grain.");
    var hits = new int[10_007];
    bool chunkOk = true;
    jobs.ForEach(hits.Length, 64, (b, e) =>
    {
        if (e - b > 64 || e <= b) chunkOk = false;
        for (int i = b; i < e; i++) Interlocked.Increment(ref hits[i]);
    });
    True(chunkOk && hits.All(h => h == 1), $"{name}: forEach coverage");

    // An exception comes out of the next wait, and the other jobs still ran.
    Step("An exception comes out of the next wait, and the other jobs still ran.");
    int after = 0;
    jobs.Spawn(() => throw new InvalidOperationException("boom"));
    jobs.Spawn(() => Interlocked.Increment(ref after));
    try
    {
        jobs.WaitAll();
        True(false, $"{name}: no exception");
    }
    catch (AggregateException e)
    {
        True(e.InnerExceptions.Count == 1 && e.InnerExceptions[0].Message == "boom", $"{name}: the job's exception");
    }
    True(after == 1, $"{name}: the other job ran");
    jobs.WaitAll(); // reported once

    try
    {
        jobs.ForEach(10, 1, (b, e) => { if (b == 3) throw new ArgumentException("three"); });
        True(false, $"{name}: forEach no exception");
    }
    catch (AggregateException e)
    {
        True(e.InnerExceptions.Count == 1, $"{name}: forEach exception");
    }

    // Unmanaged jobs: no allocation, the arguments copied.
    Step("Unmanaged jobs: no allocation, the arguments copied.");
    unsafe
    {
        long sum = 0;
        var handles = new JobHandle[64];
        for (int i = 0; i < handles.Length; i++)
            handles[i] = jobs.Spawn(&Unmanaged.Add, new Unmanaged.AddArgs { Target = &sum, Amount = i + 1 });
        foreach (var h in handles) jobs.Wait(h);
        True(sum == 64 * 65 / 2, $"{name}: unmanaged jobs, sum {sum}");
    }

    True(jobs.Pending == 0, $"{name}: nothing pending");
}

// Without workers, the caller runs the jobs.
Step("Without workers, the caller runs the jobs.");
using (var jobs = new JobScheduler(new() { Workers = 0 }))
{
    int ran = 0;
    for (int i = 0; i < 5; i++) jobs.Spawn(() => ran++);
    True(jobs.WorkerCount == 0, "no workers");
    True(jobs.Pending == 5 && ran == 0, "queued, not run");
    True(jobs.RunOne() && ran == 1, "run one");
    True(jobs.RunUpTo(2) == 2 && ran == 3, "run up to two");
    jobs.WaitAll();
    True(ran == 5 && !jobs.RunOne(), "wait all ran the rest");
}

// A job that waits on itself can never finish: a deadlock, reported.
Step("A job that waits on itself can never finish: a deadlock, reported where no other thread may run jobs.");
using (var jobs = new JobScheduler(new() { Workers = 0, ThreadSafe = false }))
{
    JobStatus? status = null;
    JobHandle self = default;
    var gate = jobs.Spawn(() => { });
    self = jobs.Spawn(() =>
    {
        try { jobs.Wait(self); }
        catch (JobException e) { status = e.Status; }
    }, gate);
    jobs.WaitAll();
    True(status == JobStatus.Deadlock, $"deadlock reported: {status}");
}

// Too many jobs: capacity is a hard limit without workers.
Step("Too many jobs: capacity is a hard limit without workers.");
using (var jobs = new JobScheduler(new() { Workers = 0, Capacity = 4 }))
{
    for (int i = 0; i < 4; i++) jobs.Spawn(() => { });
    try
    {
        jobs.Spawn(() => { });
        True(false, "a fifth job fitted");
    }
    catch (JobException e)
    {
        True(e.Status == JobStatus.TooManyJobs, "too many jobs");
    }
    jobs.WaitAll();
    jobs.Spawn(() => { });
}

// Dispose finishes what is queued.
Step("Dispose finishes what is queued.");
{
    int ran = 0;
    var jobs = new JobScheduler(new() { Workers = 0 });
    for (int i = 0; i < 10; i++) jobs.Spawn(() => ran++);
    jobs.Dispose();
    True(ran == 10, "dispose ran the jobs");
    try
    {
        jobs.Spawn(() => { });
        True(false, "spawn after dispose");
    }
    catch (ObjectDisposedException) { }
}

// Many threads spawning and waiting at once.
Step("Many threads spawning and waiting at once.");
using (var jobs = new JobScheduler())
{
    long total = 0;
    var threads = new Thread[4];
    for (int t = 0; t < threads.Length; t++)
    {
        threads[t] = new Thread(() =>
        {
            for (int round = 0; round < 200; round++)
            {
                var hs = new JobHandle[16];
                for (int i = 0; i < hs.Length; i++) hs[i] = jobs.Spawn(() => Interlocked.Increment(ref total));
                var j = jobs.Spawn(() => Interlocked.Increment(ref total), hs);
                jobs.Wait(j);
                foreach (var h in hs) True(jobs.IsDone(h), "a dependency done before its join");
            }
        });
        threads[t].Start();
    }
    foreach (var t in threads) t.Join();
    jobs.WaitAll();
    True(total == 4 * 200 * 17, $"stress total {total}");
}

if (failures != 0)
{
    Console.Error.WriteLine($"fluxion-jobs C# tests: {failures} failed");
    return 1;
}
Console.WriteLine("fluxion-jobs C# tests: ok");
return 0;

static unsafe class Unmanaged
{
    public struct AddArgs
    {
        public long* Target;
        public long Amount;
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    public static void Add(AddArgs* args) => Interlocked.Add(ref *args->Target, args->Amount);
}
