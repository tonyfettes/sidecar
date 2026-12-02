#include "moonbit_sidecar.h"

#include <stdint.h>
#include <string.h>

/*
 * Example v2 sidecar plugin demonstrating the minimal recv/send message API:
 *
 * Message format (user-defined on top of DATA frames):
 *   - Empty frame: echoes an empty frame back.
 *   - [0x01, ...payload]: echo payload back.
 *   - [0x02, a:u32le, b:u32le]: replies [0x00, (a+b):u32le], or [0x01, msg] on bad length.
 *   - [0x03, count:u32le]: streams `count` separate frames ("tick-0", "tick-1", ...).
 *   - [0x04, timeout_ms:u32le]: calls api->recv(..., timeout_ms); replies "would-block"
 *     on timeout, or echoes the next message if one arrives in time.
 *   - [0x05, exit_code:i32le]: replies "bye" and returns `exit_code` from main.
 *   - [0x06]: verifies api->socket is exposed and replies "socket-ok".
 */

static uint32_t read_u32le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static void write_u32le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static size_t format_tick(char *buf, uint32_t idx) {
  const char prefix[] = "tick-";
  size_t pos = sizeof(prefix) - 1;
  memcpy(buf, prefix, pos);
  char tmp[16];
  size_t n = 0;
  do {
    tmp[n++] = (char)('0' + (idx % 10u));
    idx /= 10u;
  } while (idx != 0);
  while (n > 0) {
    buf[pos++] = tmp[--n];
  }
  return pos;
}

static int32_t plugin_main(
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

    if (len == 0) {
      if (api->send(ctx, NULL, 0) != MOONBIT_SIDECAR_OK) {
        return 1;
      }
      continue;
    }

    uint8_t tag = data[0];
    const uint8_t *body = data + 1;
    size_t body_len = len - 1;

    switch (tag) {
      case 0x01: { /* echo */
        if (api->send(ctx, body, body_len) != MOONBIT_SIDECAR_OK) {
          return 1;
        }
        break;
      }

      case 0x02: { /* add_u32 */
        if (body_len != 8) {
          const char *msg = "add_u32 expects 8 bytes";
          uint8_t out[64];
          size_t mlen = strlen(msg);
          out[0] = 0x01;
          memcpy(out + 1, msg, mlen);
          if (api->send(ctx, out, 1 + mlen) != MOONBIT_SIDECAR_OK) {
            return 1;
          }
          break;
        }
        uint32_t sum = read_u32le(body) + read_u32le(body + 4);
        uint8_t out[5];
        out[0] = 0x00;
        write_u32le(out + 1, sum);
        if (api->send(ctx, out, sizeof(out)) != MOONBIT_SIDECAR_OK) {
          return 1;
        }
        break;
      }

      case 0x03: { /* stream N frames */
        if (body_len != 4) {
          return 1;
        }
        uint32_t count = read_u32le(body);
        for (uint32_t i = 0; i < count; i++) {
          char buf[32];
          size_t n = format_tick(buf, i);
          if (api->send(ctx, (const uint8_t *)buf, n) != MOONBIT_SIDECAR_OK) {
            return 1;
          }
        }
        break;
      }

      case 0x04: { /* timeout_probe */
        if (body_len != 4) {
          return 1;
        }
        int32_t timeout_ms = (int32_t)read_u32le(body);
        const uint8_t *next_data = NULL;
        size_t next_len = 0;
        int trc = api->recv(ctx, &next_data, &next_len, timeout_ms);
        if (trc == MOONBIT_SIDECAR_WOULD_BLOCK) {
          const char *msg = "would-block";
          if (api->send(ctx, (const uint8_t *)msg, strlen(msg)) != MOONBIT_SIDECAR_OK) {
            return 1;
          }
        } else if (trc == MOONBIT_SIDECAR_OK) {
          if (api->send(ctx, next_data, next_len) != MOONBIT_SIDECAR_OK) {
            return 1;
          }
        } else if (trc == MOONBIT_SIDECAR_EOF) {
          return 0;
        } else {
          return 1;
        }
        break;
      }

      case 0x05: { /* exit_with_code */
        int32_t code = body_len == 4 ? (int32_t)read_u32le(body) : 0;
        const char *bye = "bye";
        api->send(ctx, (const uint8_t *)bye, strlen(bye));
        return code;
      }

      case 0x06: { /* check_socket */
        const char *msg = (api->socket != -1) ? "socket-ok" : "socket-invalid";
        if (api->send(ctx, (const uint8_t *)msg, strlen(msg)) != MOONBIT_SIDECAR_OK) {
          return 1;
        }
        break;
      }

      default: {
        const char *msg = "unknown-tag";
        if (api->send(ctx, (const uint8_t *)msg, strlen(msg)) != MOONBIT_SIDECAR_OK) {
          return 1;
        }
        break;
      }
    }
  }
}

static const moonbit_sidecar_plugin_t g_plugin = {
  .abi_version = MOONBIT_SIDECAR_ABI_VERSION,
  .struct_size = sizeof(moonbit_sidecar_plugin_t),
  .main = plugin_main,
};

MOONBIT_SIDECAR_EXPORT const moonbit_sidecar_plugin_t *
moonbit_sidecar_plugin(void) {
  return &g_plugin;
}
