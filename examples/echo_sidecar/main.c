/*
 * Example standalone native sidecar built with `include/moonbit_sidecar.h`.
 *
 * Speaks a tiny custom application protocol directly over the raw TCP socket
 * (zero framing overhead imposed by `sidecar` itself):
 *   - Request:  [op:u8][len:u16le][body:len B]
 *   - op = 0x01 (echo):   writes back [len:u16le][body:len B]
 *   - op = 0x02 (stream): reads count:u8 from body[0], pushes `count` lines
 *                         "tick-0\n", "tick-1\n", ...
 *   - op = 0x03 (exit):   writes "bye\n" and exits with status body[0]
 *   - op = 0x04 (env):    verifies SIDECAR_PORT and SIDECAR_TOKEN were unset,
 *                         writes "clean\n" or "leaked\n"
 */

#define MOONBIT_SIDECAR_IMPLEMENTATION
#include "moonbit_sidecar.h"

static uint16_t read_u16le(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void write_u16le(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static bool env_exists(const char *name) {
#if defined(_WIN32)
  char tmp[8];
  return GetEnvironmentVariableA(name, tmp, (DWORD)sizeof(tmp)) > 0;
#else
  return getenv(name) != NULL;
#endif
}

int32_t moonbit_sidecar_main(moonbit_sidecar_socket_t sock) {
  static uint8_t buf[4096];
  for (;;) {
    uint8_t hdr[3];
    int rc = moonbit_sidecar_read_all(sock, hdr, sizeof(hdr));
    if (rc == 1) return 0; /* Clean TCP EOF from parent */
    if (rc != 0) return 1;

    uint8_t op = hdr[0];
    uint16_t len = read_u16le(hdr + 1);
    if (len > sizeof(buf)) return 1;
    if (len > 0 && moonbit_sidecar_read_all(sock, buf, len) != 0) return 1;

    if (op == 0x01) {
      uint8_t out_len[2];
      write_u16le(out_len, len);
      if (moonbit_sidecar_write_all(sock, out_len, 2) != 0) return 1;
      if (len > 0 && moonbit_sidecar_write_all(sock, buf, len) != 0) return 1;
    } else if (op == 0x02 && len == 1) {
      uint8_t count = buf[0];
      for (uint8_t i = 0; i < count; i++) {
        uint8_t line[8] = { 't', 'i', 'c', 'k', '-', (uint8_t)('0' + (i % 10u)), '\n', 0 };
        if (moonbit_sidecar_write_all(sock, line, 7) != 0) return 1;
      }
    } else if (op == 0x03 && len == 1) {
      const uint8_t bye[4] = { 'b', 'y', 'e', '\n' };
      moonbit_sidecar_write_all(sock, bye, sizeof(bye));
      return (int32_t)buf[0];
    } else if (op == 0x04) {
      bool leaked = env_exists("SIDECAR_PORT") || env_exists("SIDECAR_TOKEN");
      if (leaked) {
        const uint8_t msg[7] = { 'l', 'e', 'a', 'k', 'e', 'd', '\n' };
        if (moonbit_sidecar_write_all(sock, msg, sizeof(msg)) != 0) return 1;
      } else {
        const uint8_t msg[6] = { 'c', 'l', 'e', 'a', 'n', '\n' };
        if (moonbit_sidecar_write_all(sock, msg, sizeof(msg)) != 0) return 1;
      }
    } else {
      return 1;
    }
  }
}
