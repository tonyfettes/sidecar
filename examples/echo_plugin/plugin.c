#include "moonbit_sidecar.h"

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
static void sleep_ms(uint32_t ms) { Sleep(ms); }
#else
#include <time.h>
static void sleep_ms(uint32_t ms) {
  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (long)(ms % 1000) * 1000000L;
  nanosleep(&ts, NULL);
}
#endif

static atomic_int g_init_count = 0;

static int32_t plugin_init(void) {
  atomic_fetch_add(&g_init_count, 1);
  return 0;
}

static void plugin_deinit(void) {
  atomic_fetch_sub(&g_init_count, 1);
}

/* Echoes input bytes back using api->write. */
static void echo(
    const moonbit_sidecar_api_t *api,
    moonbit_sidecar_ctx_t *ctx,
    const uint8_t *input,
    size_t input_len
) {
  if (input_len > 0) {
    api->write(ctx, input, input_len);
  }
}

/* Adds two little-endian u32 integers using reserve/commit (zero-copy).
 * User-space framing: 0x00 + u32le sum on success, 0x01 + UTF-8 message on error. */
static void add_u32(
    const moonbit_sidecar_api_t *api,
    moonbit_sidecar_ctx_t *ctx,
    const uint8_t *input,
    size_t input_len
) {
  if (input_len != 8) {
    uint8_t err_tag = 0x01;
    const char *msg = "add_u32 expects 8 bytes";
    api->write(ctx, &err_tag, 1);
    api->write(ctx, (const uint8_t *)msg, strlen(msg));
    return;
  }
  uint32_t a = 0, b = 0;
  memcpy(&a, input, 4);
  memcpy(&b, input + 4, 4);
  uint32_t sum = a + b;

  uint8_t *dst = api->reserve(ctx, 5);
  if (dst == NULL) {
    return;
  }
  dst[0] = 0x00;
  memcpy(dst + 1, &sum, 4);
  api->commit(ctx, 5);
}

/* Sleeps for `delay_ms` (first 4 bytes u32le) and echoes the remaining bytes.
 * Used to verify concurrent out-of-order CALL execution. */
static void slow_echo(
    const moonbit_sidecar_api_t *api,
    moonbit_sidecar_ctx_t *ctx,
    const uint8_t *input,
    size_t input_len
) {
  if (input_len < 4) {
    return;
  }
  uint32_t delay_ms = 0;
  memcpy(&delay_ms, input, 4);
  uint32_t elapsed = 0;
  while (elapsed < delay_ms) {
    if (api->is_cancelled(ctx)) {
      return;
    }
    uint32_t step = (delay_ms - elapsed > 10) ? 10 : (delay_ms - elapsed);
    sleep_ms(step);
    elapsed += step;
  }
  if (input_len > 4) {
    api->write(ctx, input + 4, input_len - 4);
  }
}

/* Demonstrates writing partial output, hitting a user-space error, calling
 * api->reset(ctx), and emitting a user-defined error payload (0x01 + msg). */
static void partial_then_reset(
    const moonbit_sidecar_api_t *api,
    moonbit_sidecar_ctx_t *ctx,
    const uint8_t *input,
    size_t input_len
) {
  const char *garbage = "partial-uncommitted-data";
  api->write(ctx, (const uint8_t *)garbage, strlen(garbage));
  api->reset(ctx);

  uint8_t err_tag = 0x01;
  const char *prefix = "user error: ";
  api->write(ctx, &err_tag, 1);
  api->write(ctx, (const uint8_t *)prefix, strlen(prefix));
  if (input_len > 0) {
    api->write(ctx, input, input_len);
  }
}

static const moonbit_sidecar_export_t g_exports[] = {
  MOONBIT_SIDECAR_FN(echo),
  MOONBIT_SIDECAR_FN(add_u32),
  MOONBIT_SIDECAR_FN(slow_echo),
  MOONBIT_SIDECAR_FN(partial_then_reset),
};

static const moonbit_sidecar_plugin_t g_plugin = {
  .abi_version = MOONBIT_SIDECAR_ABI_VERSION,
  .struct_size = sizeof(moonbit_sidecar_plugin_t),
  .init = plugin_init,
  .deinit = plugin_deinit,
  .exports = g_exports,
  .export_count = sizeof(g_exports) / sizeof(g_exports[0]),
};

MOONBIT_SIDECAR_EXPORT const moonbit_sidecar_plugin_t *
moonbit_sidecar_plugin(void) {
  return &g_plugin;
}
