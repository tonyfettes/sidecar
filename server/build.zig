const std = @import("std");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});

    const server_exe = addServerExecutable(b, "sidecar-server", target, optimize);
    b.installArtifact(server_exe);

    // Build the C example plugin for the host/target platform so tests can load it.
    const echo_plugin_mod = b.createModule(.{
        .target = target,
        .optimize = optimize,
        .link_libc = true,
    });
    echo_plugin_mod.addIncludePath(b.path("../include"));
    echo_plugin_mod.addCSourceFile(.{
        .file = b.path("../examples/echo_plugin/plugin.c"),
        .flags = &.{ "-std=c11", "-Wall", "-Wextra" },
    });
    const echo_plugin = b.addLibrary(.{
        .linkage = .dynamic,
        .name = "echo_plugin",
        .root_module = echo_plugin_mod,
    });
    b.installArtifact(echo_plugin);

    // Run step for manual testing.
    const run_cmd = b.addRunArtifact(server_exe);
    run_cmd.step.dependOn(b.getInstallStep());
    if (b.args) |args| {
        run_cmd.addArgs(args);
    }
    const run_step = b.step("run", "Run the sidecar server");
    run_step.dependOn(&run_cmd.step);

    // Cross-compilation matrix step (`zig build dist`) using `zig cc` directly
    // for minimal binaries (POSIX links system libc; Windows uses `-nostdlib`).
    const dist_step = b.step("dist", "Cross-compile minimal sidecar-server binaries for all supported platforms");
    const DistTarget = struct {
        name: []const u8,
        zig_target: []const u8,
        filename: []const u8,
        no_crt: bool,
        posix_libs: []const []const u8,
    };
    const dist_targets = [_]DistTarget{
        .{
            .name = "macos-aarch64",
            .zig_target = "aarch64-macos.11.0",
            .filename = "sidecar-server",
            .no_crt = false,
            .posix_libs = &.{},
        },
        .{
            .name = "macos-x86_64",
            .zig_target = "x86_64-macos.11.0",
            .filename = "sidecar-server",
            .no_crt = false,
            .posix_libs = &.{},
        },
        .{
            .name = "linux-x86_64",
            .zig_target = "x86_64-linux-gnu.2.17",
            .filename = "sidecar-server",
            .no_crt = false,
            .posix_libs = &.{ "-lpthread", "-ldl" },
        },
        .{
            .name = "linux-aarch64",
            .zig_target = "aarch64-linux-gnu.2.17",
            .filename = "sidecar-server",
            .no_crt = false,
            .posix_libs = &.{ "-lpthread", "-ldl" },
        },
        .{
            .name = "windows-x86_64",
            .zig_target = "x86_64-windows-gnu",
            .filename = "sidecar-server.exe",
            .no_crt = true,
            .posix_libs = &.{},
        },
    };

    for (dist_targets) |dt| {
        const out_file = addMinimalDistBinary(b, dt.zig_target, dt.filename, dt.no_crt, dt.posix_libs);
        const install = b.addInstallFileWithDir(
            out_file,
            .{ .custom = b.fmt("dist/{s}", .{dt.name}) },
            dt.filename,
        );
        dist_step.dependOn(&install.step);
    }
}

fn addMinimalDistBinary(
    b: *std.Build,
    zig_target: []const u8,
    filename: []const u8,
    no_crt: bool,
    posix_libs: []const []const u8,
) std.Build.LazyPath {
    if (no_crt) {
        const compile = b.addSystemCommand(&.{
            b.graph.zig_exe,
            "cc",
            "-target",
            zig_target,
            "-std=c11",
            "-Oz",
            "-Wall",
            "-Wextra",
            "-fno-builtin",
            "-fno-unwind-tables",
            "-fno-asynchronous-unwind-tables",
            "-c",
        });
        compile.addPrefixedDirectoryArg("-I", b.path("../include"));
        compile.addArg("-o");
        const obj = compile.addOutputFileArg("sidecar_server.o");
        compile.addFileArg(b.path("src/sidecar_server.c"));

        const link = b.addSystemCommand(&.{
            b.graph.zig_exe,
            "cc",
            "-target",
            zig_target,
            "-nostdlib",
            "-s",
            "-Wl,-e,mainCRTStartup",
            "-Wl,--subsystem,console",
            "-o",
        });
        const exe = link.addOutputFileArg(filename);
        link.addFileArg(obj);
        link.addArgs(&.{ "-lkernel32", "-lws2_32" });
        return exe;
    } else {
        const cc = b.addSystemCommand(&.{
            b.graph.zig_exe,
            "cc",
            "-target",
            zig_target,
            "-std=c11",
            "-Oz",
            "-s",
            "-Wall",
            "-Wextra",
            "-fno-unwind-tables",
            "-fno-asynchronous-unwind-tables",
            "-o",
        });
        const exe = cc.addOutputFileArg(filename);
        cc.addPrefixedDirectoryArg("-I", b.path("../include"));
        cc.addFileArg(b.path("src/sidecar_server.c"));
        cc.addArgs(posix_libs);
        return exe;
    }
}

fn addServerExecutable(
    b: *std.Build,
    name: []const u8,
    target: std.Build.ResolvedTarget,
    optimize: std.builtin.OptimizeMode,
) *std.Build.Step.Compile {
    const os_tag = target.result.os.tag;
    const is_windows = (os_tag == .windows);
    const mod = b.createModule(.{
        .target = target,
        .optimize = optimize,
        .strip = (optimize != .Debug),
        .link_libc = !is_windows,
    });
    mod.addIncludePath(b.path("../include"));
    mod.addCSourceFile(.{
        .file = b.path("src/sidecar_server.c"),
        .flags = if (is_windows)
            &.{ "-std=c11", "-Wall", "-Wextra", "-fno-builtin" }
        else
            &.{ "-std=c11", "-Wall", "-Wextra" },
    });
    if (is_windows) {
        mod.linkSystemLibrary("kernel32", .{});
        mod.linkSystemLibrary("ws2_32", .{});
    } else if (os_tag == .linux) {
        mod.linkSystemLibrary("pthread", .{});
        mod.linkSystemLibrary("dl", .{});
    }
    const exe = b.addExecutable(.{
        .name = name,
        .root_module = mod,
    });
    if (is_windows) {
        exe.entry = .{ .symbol_name = "mainCRTStartup" };
        exe.subsystem = .Console;
    }
    return exe;
}
