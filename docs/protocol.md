# Sidecar Protocol v2 & C ABI Specification

## 1. Overview

`sidecar` provides a cross-platform, **process-isolated** dynamic-library message bridge between a MoonBit client (supporting `wasm` and `native` targets via `moonbitlang/core/async`) and a minimal single-threaded native host (`sidecar-server`, written in C11 and cross-compiled via `zig cc`).

Each plugin runs in its **own dedicated `sidecar-server` OS process**, providing full memory isolation, fault isolation, and clean resource teardown on exit. Downstream library authors compile a native shared library (`.dylib` / `.so` / `.dll`) exporting a single `moonbit_sidecar_plugin` descriptor conforming to `include/moonbit_sidecar.h`, and exchange arbitrary length-prefixed binary messages (`DATA` frames) with MoonBit over loopback TCP.

---

## 2. Transport & Lifecycle

### 2.1 Loopback TCP with One-Time Auth Token

To keep `stdin`/`stdout`/`stderr` completely free (preventing `printf` in loaded C libraries from corrupting binary framing, and allowing inherited TTY file descriptors when desired), client and server communicate over **loopback TCP (`127.0.0.1`)**:

1. **Client binds** a TCP listener on `127.0.0.1:0` (OS assigns an ephemeral port `P`).
2. **Client generates** a 32-byte one-time authentication token `T` (hex-encoded as 64 lowercase ASCII characters).
3. **Client spawns** `sidecar-server` with no command-line arguments and environment variables:
   - `SIDECAR_PORT=<P>`
   - `SIDECAR_TOKEN=<64-hex-chars>`
   - `SIDECAR_MAX_FRAME_SIZE=<N>` *(optional, default `16 MiB`)*
   The server reads and immediately unsets these three variables before entering the plugin so they do not leak into plugin code or child processes.
4. **Server connects** to `127.0.0.1:<P>`, enables `TCP_NODELAY` and non-blocking I/O, and immediately sends a `HELLO` frame containing the raw 32-byte token and host platform metadata (`ServerInfo`).
5. **Client accepts** a single connection, closes the listener socket, verifies `HELLO` (token and `abi_version`), and sends **exactly one `LOAD` frame** containing the UTF-8 path to the plugin shared library.
6. **Server opens** the shared library (`dlopen(..., RTLD_NOW | RTLD_LOCAL)` / `LoadLibraryExW`), validates `moonbit_sidecar_plugin`, and either:
   - sends `ERROR(LOAD_FAILED, ...)` and exits on failure, or
   - sends `LOADED` (empty payload) and enters `plugin->main(api, ctx)` on the OS main thread.
7. **Data Phase**: Client and plugin exchange full-duplex `DATA` frames (`Sidecar::send`/`recv` in MoonBit; `api->send`/`recv` in C).
8. **Teardown**:
   - **Client-initiated**: Client closes the TCP connection (`FIN`); `api->recv()` returns `MOONBIT_SIDECAR_EOF`; plugin cleans up and returns its exit code from `main`.
   - **Plugin-initiated**: Plugin returns `exit_code` from `main`; server flushes pending writes (`shutdown(SHUT_WR)`), closes the socket, unloads the handle, and exits with `exit_code`; client `Sidecar::recv()` observes `None` (EOF) and `Sidecar::wait()` returns `exit_code`.

---

## 3. Binary Frame Format

Every message in both directions is a framed binary packet with an **8-byte little-endian header**:

```text
 0      1      2        4             8
+------+------+--------+-------------+--------------------+
| ver  |  op  | flags  |   length    | payload (length B) |
+------+------+--------+-------------+--------------------+
  u8     u8     u16le      u32le          [length]u8
```

| Field | Type | Description |
|---|---|---|
| `version` | `u8` | Protocol version. Must be `2`. |
| `op` | `u8` | Operation code (see §4). |
| `flags` | `u16le` | Reserved bitflags. Must be `0` in v2. |
| `length` | `u32le` | Byte length of `payload`. Must not exceed `max_frame_size` (default `16 MiB` = `16,777,216` bytes). |
| `payload` | `[length]u8` | Operation-specific payload bytes. Delivered 16-byte aligned (`max_align_t`) to plugins when `length > 0`. |

---

## 4. Operations

| Op | Code | Direction | Phase | Payload |
|---|---|---|---|---|
| `HELLO` | `0x01` | server → client | Handshake | Handshake & platform metadata (see §4.1) |
| `LOAD` | `0x02` | client → server | Handshake (once) | UTF-8 path to dynamic library |
| `LOADED` | `0x03` | server → client | Handshake | Empty |
| `DATA` | `0x04` | bidirectional | Data phase | Arbitrary application bytes (may be empty) |
| `ERROR` | `0xFF` | server → client | Any phase | `code:u16le` + UTF-8 diagnostic message |

### 4.1 `HELLO` Payload Layout

All multi-byte integers are little-endian:

```text
token:          [32]u8           // Raw 32-byte auth token
abi_version:    u32le            // C plugin ABI version (2)
max_frame_size: u32le            // Maximum payload size accepted by server (default 16 MiB)
os_len:         u16le            // Byte length of os string
os:             [os_len]u8       // e.g. "macos", "linux", "windows"
arch_len:       u16le            // Byte length of arch string
arch:           [arch_len]u8     // e.g. "aarch64", "x86_64"
lib_ext_len:    u16le            // Byte length of shared library extension
lib_ext:        [lib_ext_len]u8  // e.g. "dylib", "so", "dll"
```

---

## 5. Error Codes (`ERROR.code: u16le`)

`ERROR` frames represent **sidecar framework errors only**. Application-level errors, RPC multiplexing (`req_id`), streaming, and cancellation conventions are encoded inside `DATA` payloads by the plugin and its MoonBit caller.

| Code | Name | Meaning |
|---|---|---|
| `0x0001` | `INVALID_FRAME` | Unsupported protocol version, unexpected opcode, or malformed frame |
| `0x0002` | `LOAD_FAILED` | Failed to open shared library or validate `moonbit_sidecar_plugin` |
| `0x0003` | `FRAME_TOO_LARGE` | Frame exceeds `max_frame_size` or server ran out of memory |

---

## 6. Plugin C ABI (`include/moonbit_sidecar.h`)

Shared libraries loaded via `LOAD` expose **a single required exported symbol** `moonbit_sidecar_plugin` returning a pointer to a static `moonbit_sidecar_plugin_t` descriptor:

```c
#include "moonbit_sidecar.h"

static int32_t my_main(
    const moonbit_sidecar_api_t *api,
    moonbit_sidecar_ctx_t *ctx
) {
  for (;;) {
    const uint8_t *data = NULL;
    size_t len = 0;
    int rc = api->recv(ctx, &data, &len, -1);
    if (rc == MOONBIT_SIDECAR_EOF) {
      return 0;
    }
    if (rc != MOONBIT_SIDECAR_OK) {
      return 1;
    }
    if (api->send(ctx, data, len) != MOONBIT_SIDECAR_OK) {
      return 1;
    }
  }
}

static const moonbit_sidecar_plugin_t g_plugin = {
  .abi_version = MOONBIT_SIDECAR_ABI_VERSION,
  .struct_size = sizeof(moonbit_sidecar_plugin_t),
  .main        = my_main,
};

MOONBIT_SIDECAR_EXPORT const moonbit_sidecar_plugin_t *
moonbit_sidecar_plugin(void) {
  return &g_plugin;
}
```

- **Single-threaded & lock-free host**:
  - `sidecar-server` uses no `pthread` or internal locks and runs `plugin->main` directly on the OS main thread (making GUI event loops such as macOS AppKit/Win32 and single-threaded `poll`/`epoll`/`kqueue` loops first-class).
  - `api->recv` and `api->send` are not thread-safe; if a plugin spawns its own worker threads, it synchronizes access to `api` itself.
- **Non-blocking & event-loop integration**:
  - `api->recv(ctx, &data, &len, timeout_ms)` supports blocking (`< 0`), non-blocking (`0`), and bounded timeout (`> 0`) waits while preserving partial-frame read progress.
  - `api->socket` exposes the underlying OS socket handle (`int` on POSIX, `SOCKET` on Windows) strictly for readiness waiting (`poll` / `epoll` / `kqueue` / `WSAEventSelect`). Because the host never over-reads past the current frame boundary, draining `api->recv(..., 0)` until `MOONBIT_SIDECAR_WOULD_BLOCK` whenever `api->socket` becomes readable is exact and race-free. Never call raw `read`/`write`/`close` on `api->socket`.
- **Memory ownership**:
  - Payload pointers returned by `api->recv` are owned by the host, 16-byte aligned (when `len > 0`), and valid until the next `api->recv` call or until `main` returns.
  - `api->send` writes the frame synchronously without taking ownership of `data`.

---

## 7. Multi-Platform Embedding & MoonBit `Plugin` Trait

`tonyfettes/sidecar` embeds stripped, gzip-compressed `sidecar-server` binaries for 5 platforms (`macos-aarch64`, `macos-x86_64`, `linux-x86_64`, `linux-aarch64`, `windows-x86_64`) in `embedded_server.generated.mbt`.

### 7.1 Server Resolution Priority

1. `SIDECAR_SERVER` environment variable (escape hatch for local builds or custom platforms)
2. Embedded `sidecar-server` for the host platform, decompressed on first use into `<cache_root>/sidecar-server/<sha256[:16]>/sidecar-server[.exe]` (override cache location with `SIDECAR_CACHE_DIR`)

### 7.2 Implementing `Plugin`

Downstream MoonBit libraries implement the open `Plugin` trait, receiving the server's authoritative `ServerInfo` (`os`, `arch`, `lib_ext`) and returning the raw shared-library `Bytes` for that platform:

```moonbit
struct MyPlugin {}

impl @sidecar.Plugin for MyPlugin with fn emit(_, info) {
  match (info.os, info.arch) {
    ("macos", "aarch64") => @gzip.decompress(macos_arm64_gz[:])
    ("linux", "x86_64") => @gzip.decompress(linux_x64_gz[:])
    _ => raise @sidecar.UnsupportedPlatform(platform="\{info.os}-\{info.arch}")
  }
}

let sc = @sidecar.spawn(group, MyPlugin::{})
defer sc.close()
sc.send(b"hello"[:])
let reply = sc.recv()
```

The emitted bytes are content-addressed by SHA-256 and cached under `<cache_root>/libs/<sha256[:16]>/<sha256[:16]>.<lib_ext>`. For local development or testing against an existing shared library on disk, use `spawn_path` / `open_path`.
