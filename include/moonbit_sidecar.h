#ifndef MOONBIT_SIDECAR_H
#define MOONBIT_SIDECAR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MOONBIT_SIDECAR_ABI_VERSION 1u

#if defined(_WIN32) || defined(__CYGWIN__)
#define MOONBIT_SIDECAR_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define MOONBIT_SIDECAR_EXPORT __attribute__((visibility("default")))
#else
#define MOONBIT_SIDECAR_EXPORT
#endif

/* Opaque per-call context owned by the sidecar server. */
typedef struct moonbit_sidecar_ctx moonbit_sidecar_ctx_t;

/*
 * Host API table passed to every plugin function call.
 *
 * The output buffer is owned by the sidecar server and reclaimed automatically
 * after the plugin function returns. Plugins do not need to free buffers
 * obtained from this table.
 *
 * Application-level success vs. error encoding is entirely owned by the plugin
 * and its MoonBit caller within the output byte stream.
 */
typedef struct moonbit_sidecar_api {
  /* Equals MOONBIT_SIDECAR_ABI_VERSION (1). */
  uint32_t abi_version;

  /* Equals sizeof(moonbit_sidecar_api_t) as compiled into the host server. */
  uint32_t struct_size;

  /*
   * Append `len` bytes from `data` to the call's output buffer.
   * Returns 0 on success, non-zero on error (e.g., OOM or max_frame_size exceeded).
   */
  int (*write)(moonbit_sidecar_ctx_t *ctx, const uint8_t *data, size_t len);

  /*
   * Zero-copy output API (pair with `commit`):
   * Reserve at least `cap` contiguous writable bytes at the end of the output buffer.
   * Returns NULL on error (OOM or max_frame_size exceeded).
   * The returned pointer is invalidated by any subsequent `write`, `reserve`,
   * `commit`, or `reset` call.
   */
  uint8_t *(*reserve)(moonbit_sidecar_ctx_t *ctx, size_t cap);

  /*
   * Commit `written_len` bytes previously written into the pointer returned by
   * `reserve`. `written_len` must be <= the reserved `cap`.
   * Returns 0 on success, non-zero on invalid length.
   */
  int (*commit)(moonbit_sidecar_ctx_t *ctx, size_t written_len);

  /*
   * Discard all bytes written to the output buffer so far in this call.
   * Useful when a plugin encounters an error mid-write and wants to emit a
   * user-defined error payload instead.
   */
  void (*reset)(moonbit_sidecar_ctx_t *ctx);

  /*
   * Cooperative cancellation check.
   * Returns true if the call was cancelled or the sidecar server is shutting down.
   */
  bool (*is_cancelled)(moonbit_sidecar_ctx_t *ctx);
} moonbit_sidecar_api_t;

/*
 * Unified C ABI for plugin functions registered in `moonbit_sidecar_plugin_t`
 * and invoked via CALL.
 *
 * - `input` is valid for the duration of the call and is 16-byte aligned when
 *   `input_len > 0`.
 * - Write any output (including user-defined error payloads) via `api`.
 * - If `api->write` / `api->reserve` overflows `max_frame_size` (and is not
 *   cleared by `api->reset`), the sidecar reports a framework error frame.
 */
typedef void (*moonbit_sidecar_fn_t)(
    const moonbit_sidecar_api_t *api,
    moonbit_sidecar_ctx_t *ctx,
    const uint8_t *input,
    size_t input_len
);

/* Optional plugin-level lifecycle hook signatures. */
typedef int32_t (*moonbit_sidecar_init_fn_t)(void);
typedef void (*moonbit_sidecar_deinit_fn_t)(void);

/*
 * Single exported function entry in a plugin's static export table.
 */
typedef struct moonbit_sidecar_export {
  /* Non-empty NUL-terminated UTF-8 function name resolved by FIND. */
  const char *name;
  /* Non-NULL function pointer conforming to moonbit_sidecar_fn_t. */
  moonbit_sidecar_fn_t fn;
} moonbit_sidecar_export_t;

/* Helper macro that stringifies `fn_ident` and type-checks it as moonbit_sidecar_fn_t. */
#define MOONBIT_SIDECAR_FN(fn_ident) { #fn_ident, (fn_ident) }

/*
 * Plugin descriptor returned by the single required exported entrypoint
 * `moonbit_sidecar_plugin`.
 */
typedef struct moonbit_sidecar_plugin {
  /* Must equal MOONBIT_SIDECAR_ABI_VERSION (1). */
  uint32_t abi_version;

  /* Must equal sizeof(moonbit_sidecar_plugin_t). */
  uint32_t struct_size;

  /*
   * Optional lifecycle hooks (NULL if unused):
   * - `init` is called once during LOAD; returning non-zero fails LOAD.
   * - `deinit` is called once during UNLOAD or when the sidecar connection
   *   closes, after all in-flight calls into the library have finished.
   */
  moonbit_sidecar_init_fn_t init;
  moonbit_sidecar_deinit_fn_t deinit;

  /* Static array of exported functions and its element count. */
  const moonbit_sidecar_export_t *exports;
  size_t export_count;
} moonbit_sidecar_plugin_t;

/*
 * Single required exported entrypoint symbol: `moonbit_sidecar_plugin`.
 *
 * Shared libraries loaded via LOAD must export a function named
 * `moonbit_sidecar_plugin` with this signature returning a non-NULL pointer to
 * a `moonbit_sidecar_plugin_t` descriptor that remains valid until UNLOAD.
 * All plugin handler functions and lifecycle hooks may remain `static`.
 */
typedef const moonbit_sidecar_plugin_t *(*moonbit_sidecar_plugin_entry_fn_t)(void);

#ifdef __cplusplus
}
#endif

#endif /* MOONBIT_SIDECAR_H */
