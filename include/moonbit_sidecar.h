#ifndef MOONBIT_SIDECAR_H
#define MOONBIT_SIDECAR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOONBIT_SIDECAR_ABI_VERSION 2u

#if defined(_WIN32) || defined(__CYGWIN__)
#define MOONBIT_SIDECAR_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define MOONBIT_SIDECAR_EXPORT __attribute__((visibility("default")))
#else
#define MOONBIT_SIDECAR_EXPORT
#endif

/* Opaque session context owned by the sidecar host process. */
typedef struct moonbit_sidecar_ctx moonbit_sidecar_ctx_t;

/* Status codes returned by moonbit_sidecar_api_t::recv and send. */
typedef enum moonbit_sidecar_status {
  MOONBIT_SIDECAR_OK            =  0, /* Success / complete DATA frame received */
  MOONBIT_SIDECAR_WOULD_BLOCK   =  1, /* recv timed out or no complete frame ready */
  MOONBIT_SIDECAR_EOF           =  2, /* Client closed the connection cleanly */
  MOONBIT_SIDECAR_ERR_IO        = -1, /* Socket I/O error or broken connection */
  MOONBIT_SIDECAR_ERR_TOO_LARGE = -2, /* Frame length exceeds max_frame_size */
  MOONBIT_SIDECAR_ERR_PROTOCOL  = -3, /* Peer sent an invalid or truncated frame */
  MOONBIT_SIDECAR_ERR_OOM       = -4, /* Out of memory */
  MOONBIT_SIDECAR_ERR_INVALID   = -5, /* Invalid argument */
} moonbit_sidecar_status_t;

/*
 * Host API table passed to `moonbit_sidecar_plugin_t::main`.
 *
 * Single-threaded contract: `recv` and `send` are NOT thread-safe and must be
 * invoked from a single thread (or synchronized externally by the plugin).
 * Each sidecar process hosts exactly one plugin in its own isolated address
 * space.
 */
typedef struct moonbit_sidecar_api {
  /* Equals MOONBIT_SIDECAR_ABI_VERSION (2). */
  uint32_t abi_version;

  /* Equals sizeof(moonbit_sidecar_api_t) as compiled into the host server. */
  uint32_t struct_size;

  /* Negotiated maximum payload size in bytes for a single DATA frame. */
  uint32_t max_frame_size;

  /* Reserved for alignment / future use (0). */
  uint32_t _reserved;

  /*
   * Underlying OS socket handle (`int` fd on POSIX, `SOCKET` on Windows).
   *
   * Provided strictly for readiness polling (`poll` / `epoll` / `kqueue` /
   * `WSAEventSelect`) so single-threaded event-loop plugins can wait on both
   * sidecar messages and their own event sources simultaneously.
   *
   * IMPORTANT: Do NOT call raw `read` / `recv` / `write` / `send` / `close`
   * directly on this handle; always exchange frames via `api->recv` and
   * `api->send`. After the handle reports readable, call `api->recv(..., 0)`
   * in a loop until `MOONBIT_SIDECAR_WOULD_BLOCK` to drain all ready frames.
   */
  intptr_t socket;

  /*
   * Receive the next complete DATA frame from the client.
   *
   * - `timeout_ms < 0`: block until a complete frame arrives, EOF, or error.
   * - `timeout_ms == 0`: non-blocking; advances partial reads and returns
   *   `MOONBIT_SIDECAR_WOULD_BLOCK` if no complete frame is ready yet.
   * - `timeout_ms > 0`: wait up to `timeout_ms` milliseconds total for a
   *   complete frame (preserving any partial read progress on timeout).
   *
   * On `MOONBIT_SIDECAR_OK`:
   * - `*out_data` points to the message payload (always non-NULL; 16-byte
   *   aligned when `*out_len > 0`).
   * - `*out_len` receives the byte length (0 <= *out_len <= max_frame_size).
   * - The buffer is owned by the host and remains valid until the next `recv`
   *   call or until `main` returns. Plugins must NOT free it.
   */
  int (*recv)(
      moonbit_sidecar_ctx_t *ctx,
      const uint8_t **out_data,
      size_t *out_len,
      int32_t timeout_ms
  );

  /*
   * Send one complete DATA frame to the client.
   *
   * - `len` must be <= `max_frame_size`; otherwise returns
   *   `MOONBIT_SIDECAR_ERR_TOO_LARGE` without closing the connection.
   * - `data` may be NULL when `len == 0`.
   * - Writes the entire frame before returning; does not take ownership of
   *   `data`.
   */
  int (*send)(
      moonbit_sidecar_ctx_t *ctx,
      const uint8_t *data,
      size_t len
  );
} moonbit_sidecar_api_t;

/*
 * Plugin main entrypoint invoked on the OS main thread right after `LOADED`
 * is sent to the client.
 *
 * The plugin owns its full lifecycle (initialization, message/event loop, and
 * cleanup before returning). The returned integer is used as the sidecar
 * process exit code.
 */
typedef int32_t (*moonbit_sidecar_main_fn_t)(
    const moonbit_sidecar_api_t *api,
    moonbit_sidecar_ctx_t *ctx
);

/*
 * Plugin descriptor returned by the single required exported symbol
 * `moonbit_sidecar_plugin`.
 */
typedef struct moonbit_sidecar_plugin {
  /* Must equal MOONBIT_SIDECAR_ABI_VERSION (2). */
  uint32_t abi_version;

  /* Must equal sizeof(moonbit_sidecar_plugin_t). */
  uint32_t struct_size;

  /* Required non-NULL plugin main entrypoint. */
  moonbit_sidecar_main_fn_t main;
} moonbit_sidecar_plugin_t;

/*
 * Single required exported entrypoint symbol: `moonbit_sidecar_plugin`.
 *
 * Shared libraries loaded via LOAD must export a function named
 * `moonbit_sidecar_plugin` returning a non-NULL pointer to a static
 * `moonbit_sidecar_plugin_t` descriptor.
 */
typedef const moonbit_sidecar_plugin_t *(*moonbit_sidecar_plugin_entry_fn_t)(void);

#ifdef __cplusplus
}
#endif

#endif /* MOONBIT_SIDECAR_H */
