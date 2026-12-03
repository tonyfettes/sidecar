/*
 * moonbit_sidecar.h — Single-header C11 SDK for MoonBit native sidecars.
 *
 * Usage (standard C/C++ executable):
 *
 *   #define MOONBIT_SIDECAR_IMPLEMENTATION
 *   #include "moonbit_sidecar.h"
 *
 *   int32_t moonbit_sidecar_main(moonbit_sidecar_socket_t sock) {
 *     // `sock` is a connected, mutually-authenticated loopback TCP socket
 *     // with TCP_NODELAY enabled (blocking by default; SIGPIPE ignored on POSIX).
 *     // Speak any application protocol (raw bytes, MsgPack, HTTP, JSON-RPC...).
 *     return 0;
 *   }
 *
 * Optional compile-time switches (define before including with IMPLEMENTATION):
 * - MOONBIT_SIDECAR_NO_MAIN:
 *     Do not emit `main` / `mainCRTStartup`; call `moonbit_sidecar_connect`
 *     and `moonbit_sidecar_close` yourself.
 * - MOONBIT_SIDECAR_WIN_NOSTDLIB:
 *     On Windows, emit `mainCRTStartup` (for `-nostdlib -lkernel32 -lws2_32`
 *     ultra-tiny ~6-8 KB executables with zero CRT).
 */

#ifndef MOONBIT_SIDECAR_H
#define MOONBIT_SIDECAR_H

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET moonbit_sidecar_socket_t;
#define MOONBIT_SIDECAR_INVALID_SOCKET INVALID_SOCKET
#else
typedef int moonbit_sidecar_socket_t;
#define MOONBIT_SIDECAR_INVALID_SOCKET (-1)
#endif

#define MOONBIT_SIDECAR_TOKEN_LEN 32u

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Connect to 127.0.0.1:$SIDECAR_PORT and complete the mutual 32-byte token
 * handshake using $SIDECAR_TOKEN (128 hex chars = 32B client + 32B server).
 * Immediately clears SIDECAR_PORT and SIDECAR_TOKEN from the environment.
 *
 * Returns 0 on success (writing the connected socket to `*out_sock`), -1 on error.
 */
int moonbit_sidecar_connect(moonbit_sidecar_socket_t *out_sock);

/* Gracefully half-close write side and close the socket. */
void moonbit_sidecar_close(moonbit_sidecar_socket_t sock);

/*
 * Read exactly `n` bytes from `sock`.
 * Returns:
 *   0  on success (all `n` bytes read)
 *   1  on clean EOF before any byte was read
 *  -1  on I/O error or unexpected EOF mid-read
 */
int moonbit_sidecar_read_all(moonbit_sidecar_socket_t sock, uint8_t *buf, size_t n);

/* Write all `n` bytes to `sock`. Returns 0 on success, -1 on I/O error. */
int moonbit_sidecar_write_all(moonbit_sidecar_socket_t sock, const uint8_t *buf, size_t n);

#if !defined(MOONBIT_SIDECAR_NO_MAIN)
int32_t moonbit_sidecar_main(moonbit_sidecar_socket_t sock);
#endif

#ifdef __cplusplus
}
#endif

/* ========================================================================= */
/* Implementation                                                            */
/* ========================================================================= */

#if defined(MOONBIT_SIDECAR_IMPLEMENTATION)

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

static void ms_zero(void *dst, size_t n) {
  uint8_t *p = (uint8_t *)dst;
  for (size_t i = 0; i < n; i++) p[i] = 0;
}

static size_t ms_strlen(const char *s) {
  size_t n = 0;
  while (s[n]) n++;
  return n;
}

static bool ms_ct_equal(const uint8_t *a, const uint8_t *b, size_t n) {
  uint8_t diff = 0;
  for (size_t i = 0; i < n; i++) diff |= (uint8_t)(a[i] ^ b[i]);
  return diff == 0;
}

static bool ms_parse_port(const char *s, uint16_t *out) {
  if (!s || !s[0]) return false;
  uint32_t acc = 0;
  for (size_t i = 0; s[i]; i++) {
    if (s[i] < '0' || s[i] > '9') return false;
    acc = acc * 10u + (uint32_t)(s[i] - '0');
    if (acc > 65535u) return false;
  }
  if (acc == 0) return false;
  *out = (uint16_t)acc;
  return true;
}

static int ms_hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static bool ms_parse_hex(const char *hex, uint8_t *out, size_t out_len) {
  if (!hex || ms_strlen(hex) != out_len * 2u) return false;
  for (size_t i = 0; i < out_len; i++) {
    int hi = ms_hex_nibble(hex[i * 2u]);
    int lo = ms_hex_nibble(hex[i * 2u + 1u]);
    if (hi < 0 || lo < 0) return false;
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return true;
}

int moonbit_sidecar_read_all(moonbit_sidecar_socket_t sock, uint8_t *buf, size_t n) {
  size_t got = 0;
  while (got < n) {
#if defined(_WIN32)
    size_t rem = n - got;
    int chunk = rem > 0x40000000u ? 0x40000000 : (int)rem;
    int r = recv(sock, (char *)(buf + got), chunk, 0);
    if (r > 0) {
      got += (size_t)r;
      continue;
    }
    if (r == 0) return (got == 0) ? 1 : -1;
    return -1;
#else
    ssize_t r = read(sock, buf + got, n - got);
    if (r > 0) {
      got += (size_t)r;
      continue;
    }
    if (r == 0) return (got == 0) ? 1 : -1;
    if (errno == EINTR) continue;
    return -1;
#endif
  }
  return 0;
}

int moonbit_sidecar_write_all(moonbit_sidecar_socket_t sock, const uint8_t *buf, size_t n) {
  size_t sent = 0;
  while (sent < n) {
#if defined(_WIN32)
    size_t rem = n - sent;
    int chunk = rem > 0x40000000u ? 0x40000000 : (int)rem;
    int w = send(sock, (const char *)(buf + sent), chunk, 0);
    if (w > 0) {
      sent += (size_t)w;
      continue;
    }
    return -1;
#else
    ssize_t w = write(sock, buf + sent, n - sent);
    if (w > 0) {
      sent += (size_t)w;
      continue;
    }
    if (w < 0 && errno == EINTR) continue;
    return -1;
#endif
  }
  return 0;
}

void moonbit_sidecar_close(moonbit_sidecar_socket_t sock) {
  if (sock == MOONBIT_SIDECAR_INVALID_SOCKET) return;
#if defined(_WIN32)
  shutdown(sock, SD_SEND);
  closesocket(sock);
#else
  shutdown(sock, SHUT_WR);
  close(sock);
#endif
}

static const char *ms_take_env(const char *name, char *buf, size_t cap) {
#if defined(_WIN32)
  DWORD n = GetEnvironmentVariableA(name, buf, (DWORD)cap);
  SetEnvironmentVariableA(name, NULL);
  return (n > 0 && n < (DWORD)cap) ? buf : NULL;
#else
  const char *val = getenv(name);
  if (!val) return NULL;
  size_t len = ms_strlen(val);
  if (len == 0 || len >= cap) {
    unsetenv(name);
    return NULL;
  }
  for (size_t i = 0; i <= len; i++) buf[i] = val[i];
  unsetenv(name);
  return buf;
#endif
}

int moonbit_sidecar_connect(moonbit_sidecar_socket_t *out_sock) {
  if (!out_sock) return -1;
  *out_sock = MOONBIT_SIDECAR_INVALID_SOCKET;

  char port_buf[16];
  char token_buf[160];
  const char *port_str = ms_take_env("SIDECAR_PORT", port_buf, sizeof(port_buf));
  const char *token_hex = ms_take_env("SIDECAR_TOKEN", token_buf, sizeof(token_buf));

  uint16_t port = 0;
  uint8_t tokens[MOONBIT_SIDECAR_TOKEN_LEN * 2u];
  if (!ms_parse_port(port_str, &port)) return -1;
  if (!ms_parse_hex(token_hex, tokens, sizeof(tokens))) return -1;

  const uint8_t *client_token = tokens;
  const uint8_t *server_token = tokens + MOONBIT_SIDECAR_TOKEN_LEN;

#if defined(_WIN32)
  moonbit_sidecar_socket_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
  moonbit_sidecar_socket_t s = socket(AF_INET, SOCK_STREAM, 0);
#endif
  if (s == MOONBIT_SIDECAR_INVALID_SOCKET) return -1;

  struct sockaddr_in addr;
  ms_zero(&addr, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(0x7F000001u); /* 127.0.0.1 */

  if (connect(s, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0) {
    moonbit_sidecar_close(s);
    return -1;
  }

  int one = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, (int)sizeof(one));

  /* Mutual 32-byte token handshake: send client_token, verify server_token. */
  if (moonbit_sidecar_write_all(s, client_token, MOONBIT_SIDECAR_TOKEN_LEN) != 0) {
    moonbit_sidecar_close(s);
    return -1;
  }
  uint8_t peer_token[MOONBIT_SIDECAR_TOKEN_LEN];
  if (moonbit_sidecar_read_all(s, peer_token, MOONBIT_SIDECAR_TOKEN_LEN) != 0) {
    moonbit_sidecar_close(s);
    return -1;
  }
  if (!ms_ct_equal(peer_token, server_token, MOONBIT_SIDECAR_TOKEN_LEN)) {
    moonbit_sidecar_close(s);
    return -1;
  }

  *out_sock = s;
  return 0;
}

#if !defined(MOONBIT_SIDECAR_NO_MAIN)

static int ms_entry_impl(void) {
#if defined(_WIN32)
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
#else
  signal(SIGPIPE, SIG_IGN);
#endif
  moonbit_sidecar_socket_t sock = MOONBIT_SIDECAR_INVALID_SOCKET;
  if (moonbit_sidecar_connect(&sock) != 0) {
#if defined(_WIN32)
    WSACleanup();
#endif
    return 1;
  }
  int32_t rc = moonbit_sidecar_main(sock);
  moonbit_sidecar_close(sock);
#if defined(_WIN32)
  WSACleanup();
#endif
  return (int)rc;
}

#if defined(_WIN32) && defined(MOONBIT_SIDECAR_WIN_NOSTDLIB)
void mainCRTStartup(void) {
  ExitProcess((UINT)ms_entry_impl());
}
#else
int main(void) {
  return ms_entry_impl();
}
#endif

#endif /* !MOONBIT_SIDECAR_NO_MAIN */
#endif /* MOONBIT_SIDECAR_IMPLEMENTATION */

#endif /* MOONBIT_SIDECAR_H */
