// SPDX-License-Identifier: BSL-1.0
using System.Collections.Concurrent;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Fluxion.Jobs;

/// <summary>What a call into the C core reports. The numbers are the C ABI's.</summary>
public enum JobStatus
{
    /// <summary>It worked.</summary>
    Ok = 0,
    /// <summary>Every job slot is taken: wait for some, or make the scheduler with a bigger capacity.</summary>
    TooManyJobs = 1,
    /// <summary>Every dependency edge is taken.</summary>
    TooManyEdges = 2,
    /// <summary>The scheduler's memory could not be had.</summary>
    OutOfMemory = 3,
    /// <summary>A wait that nothing could ever end: no workers, not thread-safe, and nothing left to run.</summary>
    Deadlock = 4,
    /// <summary>An argument the core refused.</summary>
    InvalidArgument = 5,
}

/// <summary>A call into the scheduler failed.</summary>
public sealed class JobException : Exception
{
    /// <summary>The core's status.</summary>
    public JobStatus Status { get; }

    /// <summary>An exception for a failed call.</summary>
    public JobException(JobStatus status)
        : base(status switch
        {
            JobStatus.TooManyJobs => "every job slot is taken",
            JobStatus.TooManyEdges => "every dependency edge is taken",
            JobStatus.OutOfMemory => "out of memory",
            JobStatus.Deadlock => "the wait can never end: no other thread may run jobs, and nothing is left to run",
            JobStatus.InvalidArgument => "invalid argument",
            _ => $"fluxion_jobs status {(int)status}",
        })
    {
        Status = status;
    }
}

/// <summary>A job: running or queued from spawn until it finishes, and done for ever after.
/// The default value is no job, and is always done.</summary>
public readonly record struct JobHandle(ulong Value)
{
    /// <summary>No job.</summary>
    public static JobHandle None => default;

    /// <summary>Whether this is no job.</summary>
    public bool IsNone => Value == 0;
}

/// <summary>How a <see cref="JobScheduler"/> is made.</summary>
public sealed class JobSchedulerOptions
{
    /// <summary>Worker threads: null for one fewer than the CPUs, 0 for none (the caller runs the jobs).</summary>
    public int? Workers { get; init; }

    /// <summary>The most jobs that may be unfinished at once.</summary>
    public int Capacity { get; init; } = 4096;

    /// <summary>The most dependency edges that may be unresolved at once.</summary>
    public int Edges { get; init; } = 8192;

    /// <summary>Whether threads other than the workers may use the scheduler at once. Without workers and without
    /// this, it is the cheaper single-threaded scheduler.</summary>
    public bool ThreadSafe { get; init; } = true;

    /// <summary>How long an idle thread spins before it sleeps, in microseconds.</summary>
    public int SpinMicroseconds { get; init; } = 50;
}

/// <summary>A job scheduler over the C core: jobs with dependencies, run on worker threads, or by whoever waits.
/// A job that throws does not stop the others; its exception comes out of the next
/// <see cref="Wait"/> or <see cref="WaitAll"/>.</summary>
public sealed unsafe class JobScheduler : IDisposable
{
    private void* _core;
    private GCHandle _self;
    private readonly ConcurrentQueue<Exception> _faults = new();

    /// <summary>Whether this platform can run worker threads.</summary>
    public static bool ThreadsAvailable => Native.ThreadsAvailable() != 0;

    /// <summary>The CPUs the process may run on.</summary>
    public static int CpuCount => (int)Native.CpuCount();

    /// <summary>The most bytes of arguments an unmanaged job may take.</summary>
    public const int PayloadSize = Native.PayloadSize;

    /// <summary>Makes a scheduler; the workers start with the first job.</summary>
    public JobScheduler(JobSchedulerOptions? options = null)
    {
        Native.CheckAbi();
        options ??= new JobSchedulerOptions();
        if (options.Workers is < 0 || options.Capacity < 0 || options.Edges < 0 || options.SpinMicroseconds < 0)
            throw new ArgumentOutOfRangeException(nameof(options));

        Native.Options o;
        Native.OptionsInit(&o);
        o.Workers = options.Workers is int w ? (uint)w : Native.WorkersAuto;
        o.Capacity = (uint)options.Capacity;
        o.Edges = (uint)options.Edges;
        o.Flags = options.ThreadSafe ? Native.ThreadSafe : 0;
        o.SpinUs = (uint)options.SpinMicroseconds;

        void* core;
        Check(Native.Create(&o, &core));
        _core = core;
        _self = GCHandle.Alloc(this);
    }

    /// <summary>The worker threads, which the caller's threads are not among.</summary>
    public int WorkerCount => (int)Native.WorkerCount(Core);

    /// <summary>Jobs that are ready and not yet started.</summary>
    public int Pending => (int)Native.Pending(Core);

    /// <summary>Runs <paramref name="action"/> as a job.</summary>
    public JobHandle Spawn(Action action) => Spawn(action, ReadOnlySpan<JobHandle>.Empty);

    /// <summary>Runs <paramref name="action"/> as a job once every job in <paramref name="after"/> has finished.</summary>
    public JobHandle Spawn(Action action, params ReadOnlySpan<JobHandle> after)
    {
        ArgumentNullException.ThrowIfNull(action);
        ManagedJob job;
        job.Action = GCHandle.ToIntPtr(GCHandle.Alloc(action));
        job.Owner = GCHandle.ToIntPtr(_self);
        var status = SpawnRaw(after, (delegate* unmanaged[Cdecl]<ManagedJob*, void>)&RunManaged, &job, sizeof(ManagedJob), out var handle);
        if (status != JobStatus.Ok)
        {
            GCHandle.FromIntPtr(job.Action).Free();
            throw new JobException(status);
        }
        return handle;
    }

    /// <summary>Runs an unmanaged function as a job, given a copy of <paramref name="args"/>: no allocation, no
    /// GC handle. <typeparamref name="T"/> may be at most <see cref="PayloadSize"/> bytes. The function must not
    /// throw.</summary>
    public JobHandle Spawn<T>(delegate* unmanaged[Cdecl]<T*, void> fn, in T args, params ReadOnlySpan<JobHandle> after)
        where T : unmanaged
    {
        if (fn == null) throw new ArgumentNullException(nameof(fn));
        if (sizeof(T) > PayloadSize) throw new ArgumentException($"{typeof(T)} is over {PayloadSize} bytes", nameof(args));
        T copy = args;
        var status = SpawnRaw(after, fn, &copy, sizeof(T), out var handle);
        Check(status);
        return handle;
    }

    /// <summary>Whether the job has finished.</summary>
    public bool IsDone(JobHandle job) => Native.IsDone(Core, job.Value) != 0;

    /// <summary>Waits for the job to finish, running jobs meanwhile.</summary>
    /// <exception cref="JobException">With <see cref="JobStatus.Deadlock"/> when nothing could finish it, which only a
    /// scheduler without workers that is not thread-safe can know; any other waits for another thread.</exception>
    /// <exception cref="AggregateException">When jobs have thrown since the last wait.</exception>
    public void Wait(JobHandle job)
    {
        Check(Native.Wait(Core, job.Value));
        ThrowFaults();
    }

    /// <summary>Waits for every job to finish, running jobs meanwhile.</summary>
    /// <exception cref="AggregateException">When jobs have thrown since the last wait.</exception>
    public void WaitAll()
    {
        Check(Native.WaitAll(Core));
        ThrowFaults();
    }

    /// <summary>Runs one ready job on this thread, if there is one.</summary>
    public bool RunOne() => Native.RunOne(Core) != 0;

    /// <summary>Runs ready jobs on this thread, at most <paramref name="limit"/>; returns how many ran.</summary>
    public int RunUpTo(int limit) => (int)Native.RunUpTo(Core, (nuint)Math.Max(limit, 0));

    /// <summary>Calls <paramref name="body"/> over [0, count) in chunks of at most <paramref name="chunk"/>,
    /// as (begin, end), spread over the workers and this thread; returns when every chunk has run.</summary>
    public void ForEach(int count, int chunk, Action<int, int> body)
    {
        ArgumentNullException.ThrowIfNull(body);
        ArgumentOutOfRangeException.ThrowIfNegative(count);
        if (count == 0) return;
        var state = new RangeState(body);
        var handle = GCHandle.Alloc(state);
        try
        {
            Native.ForEach(Core, (nuint)count, (nuint)Math.Max(chunk, 1),
                (delegate* unmanaged[Cdecl]<void*, nuint, nuint, void>)&RunRange, (void*)GCHandle.ToIntPtr(handle));
        }
        finally
        {
            handle.Free();
        }
        if (!state.Faults.IsEmpty) throw new AggregateException(state.Faults);
    }

    /// <summary>Waits for every job, then stops the workers and frees the scheduler.</summary>
    public void Dispose()
    {
        if (_core == null) return;
        Native.WaitAll(_core);
        Native.Destroy(_core);
        _core = null;
        _self.Free();
        _faults.Clear();
    }

    private void* Core => _core != null ? _core : throw new ObjectDisposedException(nameof(JobScheduler));

    private JobStatus SpawnRaw(ReadOnlySpan<JobHandle> after, void* fn, void* payload, int size, out JobHandle handle)
    {
        ulong h;
        JobStatus status;
        if (after.IsEmpty)
        {
            status = Native.Spawn(Core, fn, payload, (nuint)size, &h);
        }
        else
        {
            fixed (JobHandle* a = after)
                status = Native.SpawnAfter(Core, (ulong*)a, (nuint)after.Length, fn, payload, (nuint)size, &h);
        }
        handle = new JobHandle(status == JobStatus.Ok ? h : 0);
        return status;
    }

    private static void Check(JobStatus status)
    {
        if (status != JobStatus.Ok) throw new JobException(status);
    }

    private void ThrowFaults()
    {
        if (_faults.IsEmpty) return;
        var list = new List<Exception>();
        while (_faults.TryDequeue(out var e)) list.Add(e);
        if (list.Count > 0) throw new AggregateException(list);
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct ManagedJob
    {
        internal IntPtr Action;
        internal IntPtr Owner;
    }

    private sealed class RangeState(Action<int, int> body)
    {
        internal readonly Action<int, int> Body = body;
        internal readonly ConcurrentQueue<Exception> Faults = new();
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void RunManaged(ManagedJob* job)
    {
        var handle = GCHandle.FromIntPtr(job->Action);
        var action = (Action)handle.Target!;
        handle.Free();
        try
        {
            action();
        }
        catch (Exception e)
        {
            ((JobScheduler)GCHandle.FromIntPtr(job->Owner).Target!)._faults.Enqueue(e);
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void RunRange(void* context, nuint begin, nuint end)
    {
        var state = (RangeState)GCHandle.FromIntPtr((IntPtr)context).Target!;
        try
        {
            state.Body((int)begin, (int)end);
        }
        catch (Exception e)
        {
            state.Faults.Enqueue(e);
        }
    }
}
