// Reusable 5-platform minimal sidecar cross-compilation recipe using `zig cc`.
//
// Targets:
//   - macos-aarch64  (macOS 11.0+, dynamic libSystem, auto ad-hoc signed)
//   - macos-x86_64   (macOS 11.0+, dynamic libSystem, auto ad-hoc signed)
//   - linux-x86_64   (glibc 2.17+, ~6-8 KB stripped)
//   - linux-aarch64  (glibc 2.17+, ~6-8 KB stripped)
//   - windows-x86_64 (zero-CRT `-nostdlib`, ~5-7 KB stripped; set `win_no_crt = false`
//                     if your C code calls libc functions like malloc/printf)
//
// Usage:
//   zig build       # build for host -> zig-out/bin/echo-sidecar
//   zig build dist  # cross-compile all 5 platforms -> zig-out/dist/<platform>/

const std = @import("std");

const BINARY_NAME = "echo-sidecar";
const SOURCE_FILE = "main.c";
const INCLUDE_DIR = "../../include";
const WIN_NO_CRT = true;

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});

    // Host build for local development / testing.
    const is_windows = (target.result.os.tag == .windows);
    const mod = b.createModule(.{
        .target = target,
        .optimize = optimize,
        .strip = (optimize != .debug),
        .link_libc = !(is_windows and WIN_NO_CRT),
    });
    mod.addIncludePath(b.path(INCLUDE_DIR));
    mod.addCSourceFile(.{
        .file = b.path(SOURCE_FILE),
        .flags = if (is_windows and WIN_NO_CRT)
            &.{ "-std=c11", "-Wall", "-Wextra", "-fno-builtin", "-DMOONBIT_SIDECAR_WIN_NOSTDLIB" }
        else
            &.{ "-std=c11", "-Wall", "-Wextra" },
    });
    if (is_windows) {
        mod.linkSystemLibrary("kernel32", .{});
        mod.linkSystemLibrary("ws2_32", .{});
    }
    const exe = b.addExecutable(.{
        .name = BINARY_NAME,
        .root_module = mod,
    });
    if (is_windows and WIN_NO_CRT) {
        exe.entry = .{ .symbol_name = "mainCRTStartup" };
        exe.subsystem = .console;
    }
    b.installArtifact(exe);

    // 5-platform minimal distribution matrix (`zig build dist`).
    const dist_step = b.step("dist", "Cross-compile minimal sidecar binaries for all 5 platforms");
    const DistTarget = struct {
        name: []const u8,
        zig_target: []const u8,
        filename: []const u8,
        is_windows: bool,
    };
    const dist_targets = [_]DistTarget{
        .{ .name = "macos-aarch64", .zig_target = "aarch64-macos.11.0", .filename = BINARY_NAME, .is_windows = false },
        .{ .name = "macos-x86_64", .zig_target = "x86_64-macos.11.0", .filename = BINARY_NAME, .is_windows = false },
        .{ .name = "linux-x86_64", .zig_target = "x86_64-linux-gnu.2.17", .filename = BINARY_NAME, .is_windows = false },
        .{ .name = "linux-aarch64", .zig_target = "aarch64-linux-gnu.2.17", .filename = BINARY_NAME, .is_windows = false },
        .{ .name = "windows-x86_64", .zig_target = "x86_64-windows-gnu", .filename = BINARY_NAME ++ ".exe", .is_windows = true },
    };

    for (dist_targets) |dt| {
        const out_file = addMinimalDistBinary(b, dt.zig_target, dt.filename, dt.is_windows);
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
    is_windows: bool,
) std.Build.LazyPath {
    if (is_windows and WIN_NO_CRT) {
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
            "-DMOONBIT_SIDECAR_WIN_NOSTDLIB",
            "-c",
        });
        compile.addPrefixedDirectoryArg("-I", b.path(INCLUDE_DIR));
        compile.addArg("-o");
        const obj = compile.addOutputFileArg("sidecar.o");
        compile.addFileArg(b.path(SOURCE_FILE));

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
    }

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
    cc.addPrefixedDirectoryArg("-I", b.path(INCLUDE_DIR));
    cc.addFileArg(b.path(SOURCE_FILE));
    if (is_windows) {
        cc.addArgs(&.{ "-lkernel32", "-lws2_32" });
    }
    return exe;
}
