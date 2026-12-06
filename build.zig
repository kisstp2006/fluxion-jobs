// SPDX-License-Identifier: BSL-1.0

const std = @import("std");

const c_flags = [_][]const u8{ "-std=c11", "-Wall", "-Wextra", "-Werror" };

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});

    // The importable module. Consumers do:
    //   const jobs = @import("fluxion_jobs");
    // The Zig API over the C core, which is compiled into it.
    const mod = b.addModule("fluxion_jobs", library(b, target, optimize));
    addCore(b, mod);

    // zig build test
    const tests = b.addTest(.{
        .name = "fluxion-jobs-tests",
        .root_module = mod,
    });
    const run_tests = b.addRunArtifact(tests);
    const test_step = b.step("test", "Run the library test suite");
    test_step.dependOn(&run_tests.step);

    // zig build example
    const example_mod = b.createModule(.{
        .root_source_file = b.path("Data/Samples/demo.zig"),
        .target = target,
        .optimize = optimize,
        .imports = &.{.{ .name = "fluxion_jobs", .module = mod }},
    });
    const example = b.addExecutable(.{ .name = "fluxion-jobs-demo", .root_module = example_mod });
    b.installArtifact(example);

    const run_example = b.addRunArtifact(example);
    run_example.step.dependOn(b.getInstallStep());
    run_example.addPassthruArgs();
    b.step("example", "Build and run the demo program").dependOn(&run_example.step);

    const example_tests = b.addTest(.{ .name = "fluxion-jobs-demo-tests", .root_module = example_mod });
    test_step.dependOn(&b.addRunArtifact(example_tests).step);

    // zig build bench [-- --out jobs.json]: throughput, latency, dependencies
    // and scaling over 0..N workers, each worker count its own case. Always
    // optimised, the C core included: a debug build's timings say nothing.
    const bench_optimize: std.lang.Optimize = if (optimize == .debug) .fast else optimize;
    const bench_jobs = b.createModule(library(b, target, bench_optimize));
    addCore(b, bench_jobs);
    const bench = b.addExecutable(.{ .name = "fluxion-jobs-bench", .root_module = b.createModule(.{
        .root_source_file = b.path("Tools/Bench/bench.zig"),
        .target = target,
        .optimize = bench_optimize,
        .imports = &.{.{ .name = "fluxion_jobs", .module = bench_jobs }},
    }) });
    const run_bench = b.addRunArtifact(bench);
    run_bench.addPassthruArgs();
    b.step("bench", "Time throughput, latency and scaling over worker counts").dependOn(&run_bench.step);

    // zig build web -> zig-out/web/{index.html, fluxion-jobs-web.wasm}
    //
    // The same library, for the browser: no threads, no Io, the page's frame
    // callback runs the jobs. Built for wasm32-freestanding whatever
    // -Dtarget says, because that is the only target a browser loads.
    const wasm_target = b.resolveTargetQuery(.{ .cpu_arch = .wasm32, .os_tag = .freestanding });
    const wasm_mod = b.createModule(library(b, wasm_target, .small));
    addCore(b, wasm_mod);
    const web_mod = b.createModule(.{
        .root_source_file = b.path("Data/Samples/web.zig"),
        .target = wasm_target,
        .optimize = .small,
        .imports = &.{.{ .name = "fluxion_jobs", .module = wasm_mod }},
    });
    const web = b.addExecutable(.{ .name = "fluxion-jobs-web", .root_module = web_mod });
    web.entry = .disabled;
    web.rdynamic = true;

    const web_step = b.step("web", "Build the browser example into zig-out/web");
    web_step.dependOn(&b.addInstallArtifact(web, .{
        .dest_dir = .{ .override = .{ .custom = "web" } },
    }).step);
    web_step.dependOn(&b.addInstallFile(b.path("Data/Samples/web/index.html"), "web/index.html").step);

    // The browser build is part of the test step too: a change that breaks
    // the no-thread path should fail here, not in a browser later.
    test_step.dependOn(web_step);

    // zig build native: the C core alone, as a shared library (what C# and
    // any other language loads) and a static one (what C and C3 link), with
    // its header. C only; Zig is the compiler driver and nothing of it is
    // linked in. Always optimised (small where asked for): a debug build would
    // carry the sanitizer runtime's calls, which only Zig's linker supplies.
    const core_optimize: std.lang.Optimize = if (optimize == .debug) .fast else optimize;
    const static = b.addLibrary(.{ .name = "fluxion_jobs_static", .linkage = .static, .root_module = cModule(b, target, core_optimize, false) });
    const shared = b.addLibrary(.{ .name = "fluxion_jobs", .linkage = .dynamic, .root_module = cModule(b, target, core_optimize, true) });
    shared.installHeader(b.path("Code/Foundation/Threading/fluxion_jobs.h"), "fluxion_jobs.h");
    shared.installHeader(b.dependency("fluxion_foundation", .{}).path("Code/Foundation/Basics/fluxion_basics.h"), "fluxion_basics.h");
    const install_shared = b.addInstallArtifact(shared, .{});
    const install_static = b.addInstallArtifact(static, .{});
    const native_step = b.step("native", "Build the C core as a shared and a static library");
    native_step.dependOn(&install_shared.step);
    native_step.dependOn(&install_static.step);

    // zig build test-native: the C API from C, including the stress loops,
    // against the core built as asked (a debug build: with its sanitizer
    // checks). Part of `zig build test`.
    const c_test_mod = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = true });
    c_test_mod.addIncludePath(b.path("Code/Foundation/Threading"));
    useFoundation(b, c_test_mod);
    c_test_mod.addCSourceFile(.{ .file = b.path("UnitTests/FoundationTest/Threading/native_c.c"), .flags = &c_flags });
    c_test_mod.linkLibrary(b.addLibrary(.{ .name = "fluxion_jobs_checked", .linkage = .static, .root_module = cModule(b, target, optimize, false) }));
    const c_tests = b.addExecutable(.{ .name = "fluxion-jobs-c-tests", .root_module = c_test_mod });
    const run_c_tests = b.addRunArtifact(c_tests);
    run_c_tests.addPassthruArgs();
    const native_tests = b.step("test-native", "Run the C API tests and stress loops");
    native_tests.dependOn(&run_c_tests.step);
    test_step.dependOn(native_tests);

    // zig build stress [-- rounds]: the stress loops alone, optimised, for as
    // many rounds as asked.
    const stress_mod = b.createModule(.{ .target = target, .optimize = bench_optimize, .link_libc = true });
    stress_mod.addIncludePath(b.path("Code/Foundation/Threading"));
    useFoundation(b, stress_mod);
    stress_mod.addCSourceFile(.{ .file = b.path("UnitTests/FoundationTest/Threading/native_c.c"), .flags = &(c_flags ++ [_][]const u8{"-DFX_JOBS_STRESS_ONLY"}) });
    stress_mod.linkLibrary(b.addLibrary(.{ .name = "fluxion_jobs_stress", .linkage = .static, .root_module = cModule(b, target, bench_optimize, false) }));
    const stress = b.addExecutable(.{ .name = "fluxion-jobs-stress", .root_module = stress_mod });
    const run_stress = b.addRunArtifact(stress);
    run_stress.addPassthruArgs();
    b.step("stress", "Run the C stress loops, optimised (-- <rounds>)").dependOn(&run_stress.step);

    // zig build test-managed: the shared library, and the C# binding's tests
    // run against it (.NET 10).
    const dotnet = b.option([]const u8, "dotnet", "Path to the .NET SDK executable") orelse "dotnet";
    const managed = b.addSystemCommand(&.{ dotnet, "run", "--project" });
    managed.addFileArg(b.path("UnitTests/FoundationTest/Threading/Fluxion.Jobs.Tests/Fluxion.Jobs.Tests.csproj"));
    managed.addArgs(&.{ "--configuration", "Release" });
    managed.addDirectoryArg2(.{ .relative = .{ .base = if (target.result.os.tag == .windows) .install_bin else .install_lib } }, .{ .prefix = "--property:FluxionJobsNativeDir=" });
    managed.step.dependOn(&install_shared.step);
    b.step("test-managed", "Build the shared library and run the C# tests against it").dependOn(&managed.step);

    // zig build test-c3: the C3 module's tests, linked against the static
    // library. c3c is looked for on PATH unless -Dc3c says where.
    const c3c = b.option([]const u8, "c3c", "Path to the C3 compiler (c3c)") orelse "c3c";
    const c3 = b.addSystemCommand(&.{ c3c, "compile-test", "--test-quiet" });
    c3.addFileArg2(b.path("Code/Foundation/Threading/C3/fluxion_jobs.c3"), .{ .make_absolute = true });
    c3.addFileArg2(b.path("UnitTests/FoundationTest/Threading/jobs_test.c3"), .{ .make_absolute = true });
    c3.addArg("-l");
    c3.addFileArg2(static.getEmittedBin(), .{ .make_absolute = true });
    c3.addArg("--obj-out");
    _ = c3.addOutputDirectoryArg2("c3-obj", .{ .make_absolute = true });
    c3.addArg("-o");
    _ = c3.addOutputFileArg2("fluxion-jobs-c3-tests", .{ .make_absolute = true });
    // c3c leaves a build/ directory wherever it runs; somewhere that is not
    // the source tree.
    const c3_scratch = b.addWriteFiles();
    _ = c3_scratch.add("README", "c3c working directory");
    c3.setCwd(c3_scratch.getDirectory());
    b.step("test-c3", "Build the static library and run the C3 module's tests against it").dependOn(&c3.step);

    // zig build docs -> zig-out/docs
    const docs_lib = b.addLibrary(.{ .name = "fluxion-jobs", .root_module = mod });
    const install_docs = b.addInstallDirectory(.{
        .source_dir = docs_lib.getEmittedDocs(),
        .install_dir = .prefix,
        .install_subdir = "docs",
    });
    b.step("docs", "Generate API documentation into zig-out/docs").dependOn(&install_docs.step);
}

/// The Zig module's options. The C library is linked wherever there is one
/// (threads, locks and clocks come from it); on wasm32-freestanding - a
/// browser build - there is none and the core needs none.
fn library(b: *std.Build, target: std.Build.ResolvedTarget, optimize: std.lang.Optimize) std.Build.Module.CreateOptions {
    const ident = b.dependency("fluxion_id", .{ .target = target, .optimize = optimize });
    return .{
        .root_source_file = b.path("src/root.zig"),
        .target = target,
        .optimize = optimize,
        .link_libc = target.result.os.tag != .freestanding,
        .imports = &.{
            .{ .name = "fluxion_id", .module = ident.module("fluxion_id") },
        },
    };
}

/// The C core, compiled into a Zig module.
fn addCore(b: *std.Build, mod: *std.Build.Module) void {
    mod.addIncludePath(b.path("Code/Foundation/Threading"));
    useFoundation(b, mod);
    mod.addCSourceFile(.{ .file = b.path("Code/Foundation/Threading/Implementation/fluxion_jobs.c"), .flags = &c_flags });
}

/// The C core on its own: for a shared library, its API exported.
fn cModule(b: *std.Build, target: std.Build.ResolvedTarget, optimize: std.lang.Optimize, shared: bool) *std.Build.Module {
    const m = b.createModule(.{ .target = target, .optimize = optimize, .link_libc = target.result.os.tag != .freestanding, .pic = true });
    m.addIncludePath(b.path("Code/Foundation/Threading"));
    useFoundation(b, m);
    m.addCSourceFile(.{
        .file = b.path("Code/Foundation/Threading/Implementation/fluxion_jobs.c"),
        .flags = if (shared) &(c_flags ++ [_][]const u8{ "-DFX_JOBS_SHARED", "-DFX_JOBS_BUILD" }) else &c_flags,
    });
    return m;
}

/// The Fluxion Foundation's headers: fluxion_basics.h, which the C header
/// includes, and fluxion_test.h, which the C tests do.
fn useFoundation(b: *std.Build, m: anytype) void {
    const foundation = b.dependency("fluxion_foundation", .{});
    m.addIncludePath(foundation.path("Code/Foundation/Basics"));
    m.addIncludePath(foundation.path("Code/Foundation/Testing"));
}
