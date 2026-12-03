# Sidecar: Native Sidecar Packaging & Pure-TCP Runtime for MoonBit

## 1. Overview

`tonyfettes/sidecar` is a pure MoonBit library (`wasm` + `native` targets) plus a single-header C11 SDK (`include/moonbit_sidecar.h`) and 5-platform `zig cc` packaging toolkit for shipping process-isolated native helpers with MoonBit packages (for example, giving `wasm` targets native escape hatches such as TTY, PTY, clipboard, file watchers, or OS APIs).

Key design properties:
- **Zero embedded binaries in `tonyfettes/sidecar` itself**: each downstream plugin compiles directly into a tiny standalone native executable (~4–18 KB raw, ~2–3 KB gzipped per platform).
- **Pure TCP after handshake**: `sidecar` handles process spawning, loopback TCP setup, mutual CSPRNG token authentication, and lifecycle cleanup—then hands you the raw `@socket.Tcp` stream. Speak MessagePack, HTTP, JSON-RPC, newline-delimited events, or custom binary framing with zero double-framing overhead.
- **Zero-cost cache hits**: `Bundle` embeds gzip-compressed `b"\x..."` bytes literals (1.0x compiled `.wasm`/native size, 1 AST node, zero runtime decoding) with build-time precomputed cache keys—cache hits skip decompression and hashing completely.
- **Stdio stays completely free**: `stdin`, `stdout`, and `stderr` default to `Inherit`, allowing TTY/console helpers to inherit the controlling terminal directly and restore terminal state automatically on TCP EOF if the MoonBit host exits or crashes.

---

## 2. Transport & Security Model

### 2.1 Handshake Protocol

1. **Host binds** a TCP listener on `127.0.0.1:0` (ephemeral port `P`).
2. **Host generates** 64 cryptographically secure random bytes from the OS CSPRNG (`@env.rand(64)`, falling back to `/dev/urandom` on POSIX; fails closed with `EntropyUnavailable` if neither is available), split into:
   - `client_token` (bytes `0..32`)
   - `server_token` (bytes `32..64`)
3. **Host spawns** the sidecar executable with no command-line arguments and two environment variables:
   - `SIDECAR_PORT=<P>`
   - `SIDECAR_TOKEN=<128 lowercase hex chars>`
4. **Sidecar reads and immediately unsets** `SIDECAR_PORT` and `SIDECAR_TOKEN`, connects to `127.0.0.1:<P>` with `TCP_NODELAY`, writes the raw 32-byte `client_token`, and reads 32 bytes.
5. **Host accept loop (DoS-resilient)**:
   - Within `startup_timeout_ms`, the host accepts incoming connections, reads 32 bytes (with a bounded per-connection timeout), and compares with `client_token` in constant time.
   - Any unauthenticated or stalled connection is closed individually while the listener keeps waiting for the real child process.
   - Once a valid `client_token` arrives, the host closes the listener socket immediately, writes the 32-byte `server_token`, and returns the `Sidecar` handle.
6. **Sidecar verifies** `server_token` in constant time and enters application logic directly on the raw TCP socket.
7. **Teardown**: Closing `sidecar.close()` sends TCP `FIN`, allowing the sidecar to clean up (e.g., restore terminal cooked mode) and exit cleanly.

### 2.2 Trust Boundaries

- **Defended**:
  - **Memory & fault isolation**: each plugin runs in its own OS process (MMU address space isolation; a crash in one helper cannot corrupt the host or other helpers).
  - **Cross-UID local hijacking & DoS**: 256-bit OS CSPRNG mutual authentication over `127.0.0.1` + anti-DoS accept loop + immediate listener close.
  - **Cache poisoning (cross-UID)**: executables are materialized into a `0o700` user-private cache directory via `CreateNew` temp files + `chmod 0o700` + atomic `rename`. When `$XDG_CACHE_HOME` / `$HOME` / `$LOCALAPPDATA` are unset, a fresh private `@fs.tmpdir(prefix="moonbit-sidecar-")` directory is allocated rather than using a world-writable fixed `/tmp` path.
- **Out of scope by default**:
  - Malicious processes running under the **same OS UID** (same trust domain under OS security models).
  - Restricting OS permissions of an **untrusted/malicious plugin itself** (the helper runs with the host's UID unless wrapped in an OS sandbox such as Landlock/seccomp, Seatbelt, or AppContainer).

---

## 3. Single-Header C11 SDK (`include/moonbit_sidecar.h`)

Write a standalone native helper in one C file:

```c
#define MOONBIT_SIDECAR_IMPLEMENTATION
#include "moonbit_sidecar.h"

int32_t moonbit_sidecar_main(moonbit_sidecar_socket_t sock) {
  // `sock` is a connected, mutually-authenticated raw TCP socket
  // (`int` on POSIX, `SOCKET` on Windows) with TCP_NODELAY enabled.
  // Use `moonbit_sidecar_read_all` / `moonbit_sidecar_write_all`,
  // or integrate `sock` directly with `poll`/`kqueue`/`WSAEventSelect`.
  return 0;
}
```

Compile-time switches:
- `#define MOONBIT_SIDECAR_NO_MAIN`: keep your own `main()` and call `moonbit_sidecar_connect(&sock)` / `moonbit_sidecar_close(sock)` directly.
- `#define MOONBIT_SIDECAR_WIN_NOSTDLIB`: emit `mainCRTStartup` on Windows for `-nostdlib -lkernel32 -lws2_32` builds (~4–8 KB raw, ~1.7–4 KB gzipped).

Non-C languages (Rust, Zig, Go, Swift) can participate without using the C header at all: read `SIDECAR_PORT` and `SIDECAR_TOKEN`, connect to `127.0.0.1:<port>`, send the first 32 raw token bytes, verify the 32-byte reply matches the second 32 bytes, then speak your application protocol directly on the TCP stream.

---

## 4. 5-Platform Cross-Compilation & Embedding Workflow

See `examples/echo_sidecar/` for a complete copy-pasteable template:

1. **Cross-compile 5 minimal binaries on a single machine with Zig** (no Xcode or MSVC required):
   ```sh
   cd examples/echo_sidecar
   zig build dist
   ```
   Produces stripped binaries under `zig-out/dist/<platform>/`:
   - `macos-aarch64` (`aarch64-macos.11.0`)
   - `macos-x86_64` (`x86_64-macos.11.0`)
   - `linux-x86_64` (`x86_64-linux-gnu.2.17`)
   - `linux-aarch64` (`aarch64-linux-gnu.2.17`)
   - `windows-x86_64` (`x86_64-windows-gnu`, optional zero-CRT `-nostdlib`)

2. **Generate a compact `@sidecar.Bundle` MoonBit file** (`gzip` + single `b"\x..."` literal per platform + precomputed cache key):
   ```sh
   moon run --target native scripts/embed.mbtx -- \
     --name my-helper \
     --dist-dir path/to/zig-out/dist \
     --out embedded_helper.generated.mbt \
     --binding my_helper \
     --env-override MY_HELPER_BIN \
     --type-prefix @sidecar. \
     --public
   ```

3. **Spawn from MoonBit**:
   ```moonbit
   @async.with_task_group(group => {
     let sc = @sidecar.spawn(group, my_helper)
     defer sc.close()
     let tcp = sc.tcp()
     tcp.write(b"hello"[:])
     ...
   })
   ```
   During local development, set `MY_HELPER_BIN=./path/to/local/binary` to bypass the embedded bundle and run your freshly compiled binary directly.
