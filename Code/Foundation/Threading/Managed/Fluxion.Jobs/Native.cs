// SPDX-License-Identifier: BSL-1.0
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Fluxion.Jobs;

/// <summary>The C core's API, as Code/Foundation/Threading/fluxion_jobs.h declares it.</summary>
internal static unsafe partial class Native
{
    private const string Library = "fluxion_jobs";

    internal const uint AbiVersion = 1;
    internal const uint WorkersAuto = 0xffffffff;
    internal const uint ThreadSafe = 1;
    internal const int PayloadSize = 64;

    [StructLayout(LayoutKind.Sequential)]
    internal struct Allocator
    {
        internal delegate* unmanaged[Cdecl]<void*, nuint, nuint, void*> Alloc;
        internal delegate* unmanaged[Cdecl]<void*, void*, nuint, nuint, void> Free;
        internal void* Context;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct Options
    {
        internal uint Workers;
        internal uint Capacity;
        internal uint Edges;
        internal uint Flags;
        internal uint SpinUs;
        internal uint Reserved;
        internal nuint StackSize;
        internal Allocator Allocator;
    }

    [LibraryImport(Library, EntryPoint = "fx_jobs_options_init")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void OptionsInit(Options* options);

    [LibraryImport(Library, EntryPoint = "fx_jobs_abi_version")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial uint AbiVersionOf();

    [LibraryImport(Library, EntryPoint = "fx_jobs_threads_available")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int ThreadsAvailable();

    [LibraryImport(Library, EntryPoint = "fx_jobs_cpu_count")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial uint CpuCount();

    [LibraryImport(Library, EntryPoint = "fx_jobs_create")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial JobStatus Create(Options* options, void** jobs);

    [LibraryImport(Library, EntryPoint = "fx_jobs_destroy")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void Destroy(void* jobs);

    [LibraryImport(Library, EntryPoint = "fx_jobs_worker_count")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial uint WorkerCount(void* jobs);

    [LibraryImport(Library, EntryPoint = "fx_jobs_spawn")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial JobStatus Spawn(void* jobs, void* fn, void* payload, nuint size, ulong* handle);

    [LibraryImport(Library, EntryPoint = "fx_jobs_spawn_after")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial JobStatus SpawnAfter(void* jobs, ulong* after, nuint afterCount, void* fn, void* payload, nuint size, ulong* handle);

    [LibraryImport(Library, EntryPoint = "fx_jobs_is_done")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int IsDone(void* jobs, ulong handle);

    [LibraryImport(Library, EntryPoint = "fx_jobs_pending")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial uint Pending(void* jobs);

    [LibraryImport(Library, EntryPoint = "fx_jobs_wait")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial JobStatus Wait(void* jobs, ulong handle);

    [LibraryImport(Library, EntryPoint = "fx_jobs_wait_all")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial JobStatus WaitAll(void* jobs);

    [LibraryImport(Library, EntryPoint = "fx_jobs_run_one")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial int RunOne(void* jobs);

    [LibraryImport(Library, EntryPoint = "fx_jobs_run_up_to")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial nuint RunUpTo(void* jobs, nuint limit);

    [LibraryImport(Library, EntryPoint = "fx_jobs_for_each")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    internal static partial void ForEach(void* jobs, nuint count, nuint chunk, void* fn, void* context);

    /// <summary>Throws unless the loaded library speaks this binding's ABI.</summary>
    internal static void CheckAbi()
    {
        uint found = AbiVersionOf();
        if (found != AbiVersion)
            throw new InvalidOperationException($"fluxion_jobs ABI version {found}, this binding needs {AbiVersion}");
    }
}
