/*
 * Minimal cross-platform single-plugin sidecar host in C11.
 *
 * Single-threaded, lock-free framed message bridge:
 * - POSIX (macOS / Linux): dynamically links libc (+ libdl on Linux) via `zig cc -Oz -s`.
 * - Windows (x86_64): compiled with `-Oz -fno-builtin` and linked with
 *   `-nostdlib -s -Wl,-e,mainCRTStartup -Wl,--subsystem,console -lkernel32 -lws2_32`
 *   (zero CRT overhead).
 */

#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#elif !defined(_WIN32_WINNT) || (_WIN32_WINNT < 0x0600)
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif

#include "moonbit_sidecar.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

/* ========================================================================= */
/* Compile-time platform metadata                                            */
/* ========================================================================= */

#if defined(_WIN32)
#define HOST_OS "windows"
#define HOST_LIB_EXT "dll"
#elif defined(__APPLE__)
#define HOST_OS "macos"
#define HOST_LIB_EXT "dylib"
#elif defined(__linux__)
#define HOST_OS "linux"
#define HOST_LIB_EXT "so"
#else
#define HOST_OS "unknown"
#define HOST_LIB_EXT "so"
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#define HOST_ARCH "aarch64"
#elif defined(__x86_64__) || defined(_M_X64)
#define HOST_ARCH "x86_64"
#elif defined(__i386__) || defined(_M_IX86)
#define HOST_ARCH "x86"
#elif defined(__riscv) && (__riscv_xlen == 64)
#define HOST_ARCH "riscv64"
#else
#define HOST_ARCH "unknown"
#endif

/* ========================================================================= */
/* Protocol v2 constants                                                     */
/* ========================================================================= */

#define PROTOCOL_VERSION 2u
#define HEADER_LEN 8u
#define TOKEN_LEN 32u
#define DEFAULT_MAX_FRAME_SIZE (16u * 1024u * 1024u)

enum {
  OP_HELLO  = 0x01,
  OP_LOAD   = 0x02,
  OP_LOADED = 0x03,
  OP_DATA   = 0x04,
  OP_ERROR  = 0xFF,
};

enum {
  ERR_INVALID_FRAME   = 0x0001,
  ERR_LOAD_FAILED     = 0x0002,
  ERR_FRAME_TOO_LARGE = 0x0003,
};

/* ========================================================================= */
/* Tiny freestanding memory / string primitives                              */
/* ========================================================================= */

#if defined(_WIN32)

void *memcpy(void *dst, const void *src, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  for (size_t i = 0; i < n; i++) d[i] = s[i];
  return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  if (d < s) {
    for (size_t i = 0; i < n; i++) d[i] = s[i];
  } else {
    for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
  }
  return dst;
}

void *memset(void *dst, int v, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  uint8_t b = (uint8_t)v;
  for (size_t i = 0; i < n; i++) d[i] = b;
  return dst;
}

static size_t sc_strlen(const char *s) {
  size_t n = 0;
  while (s[n]) n++;
  return n;
}

static HANDLE g_heap = NULL;

static void *sc_malloc(size_t n) {
  return HeapAlloc(g_heap, 0, n ? n : 1);
}

static void sc_free(void *ptr) {
  if (ptr) HeapFree(g_heap, 0, ptr);
}

static void *sc_alloc_aligned16(size_t n) {
  size_t need = (n ? n : 1) + 16 + sizeof(void *);
  if (need < n) return NULL;
  void *raw = HeapAlloc(g_heap, 0, need);
  if (!raw) return NULL;
  uintptr_t addr = ((uintptr_t)raw + sizeof(void *) + 15u) & ~(uintptr_t)15u;
  ((void **)addr)[-1] = raw;
  return (void *)addr;
}

static void sc_free_aligned16(void *ptr) {
  if (ptr) HeapFree(g_heap, 0, ((void **)ptr)[-1]);
}

#else /* POSIX */

static size_t sc_strlen(const char *s) { return strlen(s); }
static void *sc_malloc(size_t n) { return malloc(n ? n : 1); }
static void sc_free(void *ptr) { free(ptr); }

static char *sc_strndup(const char *s, size_t n) {
  char *out = (char *)sc_malloc(n + 1);
  if (!out) return NULL;
  if (n > 0) memcpy(out, s, n);
  out[n] = '\0';
  return out;
}

static void *sc_alloc_aligned16(size_t n) {
  void *p = NULL;
  if (posix_memalign(&p, 16, n ? n : 1) != 0) return NULL;
  return p;
}

static void sc_free_aligned16(void *ptr) { free(ptr); }

#endif

/* ========================================================================= */
/* Little-endian helpers & string formatting (no snprintf needed)            */
/* ========================================================================= */

static uint32_t read_u32le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static void write_u16le(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void write_u32le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

struct str_buf {
  char *buf;
  size_t len;
  size_t cap;
};

static void sb_append_n(struct str_buf *sb, const char *s, size_t n) {
  if (sb->len + 1 >= sb->cap) return;
  size_t avail = sb->cap - 1 - sb->len;
  if (n > avail) n = avail;
  memcpy(sb->buf + sb->len, s, n);
  sb->len += n;
  sb->buf[sb->len] = '\0';
}

static void sb_append(struct str_buf *sb, const char *s) {
  sb_append_n(sb, s, sc_strlen(s));
}

static void sb_append_u64(struct str_buf *sb, uint64_t v) {
  char tmp[24];
  size_t n = 0;
  do {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  } while (v != 0 && n < sizeof(tmp));
  while (n > 0) {
    char c = tmp[--n];
    sb_append_n(sb, &c, 1);
  }
}

/* ========================================================================= */
/* Platform sockets, polling, monotonic clock, and dynamic libraries         */
/* ========================================================================= */

enum {
  SOCK_IO_OK = 0,
  SOCK_IO_WOULD_BLOCK = 1,
  SOCK_IO_EOF = 2,
  SOCK_IO_ERR = -1,
};

#if defined(_WIN32)

typedef SOCKET socket_handle_t;
typedef HMODULE lib_handle_t;
#define INVALID_SOCK INVALID_SOCKET

static uint64_t monotonic_ms(void) {
  return (uint64_t)GetTickCount64();
}

static bool sock_set_nonblocking(socket_handle_t s) {
  u_long mode = 1;
  return ioctlsocket(s, FIONBIO, &mode) == 0;
}

static int sock_poll_event(socket_handle_t s, short events, int32_t timeout_ms) {
  WSAPOLLFD pfd;
  pfd.fd = s;
  pfd.events = events;
  pfd.revents = 0;
  int rc = WSAPoll(&pfd, 1, timeout_ms);
  if (rc < 0) return -1;
  if (rc == 0) return 0;
  return 1;
}

static int sock_poll_read(socket_handle_t s, int32_t timeout_ms) {
  return sock_poll_event(s, POLLRDNORM, timeout_ms);
}

static int sock_poll_write(socket_handle_t s, int32_t timeout_ms) {
  return sock_poll_event(s, POLLWRNORM, timeout_ms);
}

static int sock_read_some(socket_handle_t s, uint8_t *buf, size_t cap, size_t *out_n) {
  int chunk = cap > 0x40000000u ? 0x40000000 : (int)cap;
  int r = recv(s, (char *)buf, chunk, 0);
  if (r > 0) {
    *out_n = (size_t)r;
    return SOCK_IO_OK;
  }
  if (r == 0) return SOCK_IO_EOF;
  int err = WSAGetLastError();
  if (err == WSAEWOULDBLOCK) return SOCK_IO_WOULD_BLOCK;
  return SOCK_IO_ERR;
}

static int sock_write_all(socket_handle_t s, const uint8_t *buf, size_t n) {
  while (n > 0) {
    int chunk = n > 0x40000000u ? 0x40000000 : (int)n;
    int w = send(s, (const char *)buf, chunk, 0);
    if (w > 0) {
      buf += (size_t)w;
      n -= (size_t)w;
      continue;
    }
    if (w == 0) return -1;
    int err = WSAGetLastError();
    if (err == WSAEWOULDBLOCK) {
      if (sock_poll_write(s, -1) <= 0) return -1;
      continue;
    }
    return -1;
  }
  return 0;
}

static void sock_shutdown_write(socket_handle_t s) { shutdown(s, SD_SEND); }
static void sock_close(socket_handle_t s) { closesocket(s); }

static socket_handle_t connect_loopback(uint16_t port) {
  socket_handle_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) return INVALID_SOCKET;
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(0x7F000001u); /* 127.0.0.1 */
  if (connect(s, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0) {
    closesocket(s);
    return INVALID_SOCKET;
  }
  int one = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, (int)sizeof(one));
  if (!sock_set_nonblocking(s)) {
    closesocket(s);
    return INVALID_SOCKET;
  }
  return s;
}

static bool lib_open(const char *path, size_t path_len, lib_handle_t *out_h, char *err_buf, size_t err_cap) {
  struct str_buf sb = { err_buf, 0, err_cap };
  err_buf[0] = '\0';
  if (path_len > 0x7FFFFFFEu) {
    sb_append(&sb, "library path too long");
    return false;
  }
  int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, (int)path_len, NULL, 0);
  if (wlen <= 0) {
    sb_append(&sb, "invalid UTF-8 library path");
    return false;
  }
  wchar_t *wpath = (wchar_t *)sc_malloc(((size_t)wlen + 1) * sizeof(wchar_t));
  if (!wpath) {
    sb_append(&sb, "out of memory loading library");
    return false;
  }
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, (int)path_len, wpath, wlen);
  wpath[wlen] = 0;

  HMODULE h = LoadLibraryExW(wpath, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!h) h = LoadLibraryW(wpath);
  sc_free(wpath);
  if (!h) {
    sb_append(&sb, "LoadLibraryExW failed for '");
    sb_append_n(&sb, path, path_len);
    sb_append(&sb, "' (error ");
    sb_append_u64(&sb, (uint64_t)GetLastError());
    sb_append(&sb, ")");
    return false;
  }
  *out_h = h;
  return true;
}

static void *lib_sym(lib_handle_t h, const char *name) {
  return (void *)(uintptr_t)GetProcAddress(h, name);
}

static void lib_close(lib_handle_t h) { FreeLibrary(h); }

#else /* POSIX */

typedef int socket_handle_t;
typedef void *lib_handle_t;
#define INVALID_SOCK (-1)

static uint64_t monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000l);
}

static bool sock_set_nonblocking(socket_handle_t s) {
  int flags = fcntl(s, F_GETFL, 0);
  if (flags < 0) return false;
  return fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}

static int sock_poll_event(socket_handle_t s, short events, int32_t timeout_ms) {
  struct pollfd pfd;
  pfd.fd = s;
  pfd.events = events;
  pfd.revents = 0;
  int rc = poll(&pfd, 1, timeout_ms);
  if (rc < 0) {
    if (errno == EINTR) return 2; /* caller re-checks deadline */
    return -1;
  }
  if (rc == 0) return 0;
  return 1;
}

static int sock_poll_read(socket_handle_t s, int32_t timeout_ms) {
  return sock_poll_event(s, POLLIN, timeout_ms);
}

static int sock_poll_write(socket_handle_t s, int32_t timeout_ms) {
  return sock_poll_event(s, POLLOUT, timeout_ms);
}

static int sock_read_some(socket_handle_t s, uint8_t *buf, size_t cap, size_t *out_n) {
  for (;;) {
    ssize_t r = read(s, buf, cap);
    if (r > 0) {
      *out_n = (size_t)r;
      return SOCK_IO_OK;
    }
    if (r == 0) return SOCK_IO_EOF;
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return SOCK_IO_WOULD_BLOCK;
    return SOCK_IO_ERR;
  }
}

static int sock_write_all(socket_handle_t s, const uint8_t *buf, size_t n) {
  while (n > 0) {
    ssize_t w = write(s, buf, n);
    if (w > 0) {
      buf += (size_t)w;
      n -= (size_t)w;
      continue;
    }
    if (w == 0) return -1;
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      int pr = sock_poll_write(s, -1);
      if (pr < 0) return -1;
      continue;
    }
    return -1;
  }
  return 0;
}

static void sock_shutdown_write(socket_handle_t s) { shutdown(s, SHUT_WR); }
static void sock_close(socket_handle_t s) { close(s); }

static socket_handle_t connect_loopback(uint16_t port) {
  socket_handle_t s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) return INVALID_SOCK;
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(0x7F000001u); /* 127.0.0.1 */
  if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(s);
    return INVALID_SOCK;
  }
  int one = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  if (!sock_set_nonblocking(s)) {
    close(s);
    return INVALID_SOCK;
  }
  return s;
}

static bool lib_open(const char *path, size_t path_len, lib_handle_t *out_h, char *err_buf, size_t err_cap) {
  struct str_buf sb = { err_buf, 0, err_cap };
  err_buf[0] = '\0';
  char *path_cstr = sc_strndup(path, path_len);
  if (!path_cstr) {
    sb_append(&sb, "out of memory loading library");
    return false;
  }
  void *h = dlopen(path_cstr, RTLD_NOW | RTLD_LOCAL);
  sc_free(path_cstr);
  if (!h) {
    const char *e = dlerror();
    sb_append(&sb, e ? e : "dlopen failed");
    return false;
  }
  *out_h = h;
  return true;
}

static void *lib_sym(lib_handle_t h, const char *name) { return dlsym(h, name); }
static void lib_close(lib_handle_t h) { dlclose(h); }

#endif

/* ========================================================================= */
/* Framing helpers                                                           */
/* ========================================================================= */

static void encode_header(uint8_t out[HEADER_LEN], uint8_t op, uint32_t length) {
  out[0] = PROTOCOL_VERSION;
  out[1] = op;
  write_u16le(out + 2, 0);
  write_u32le(out + 4, length);
}

static int send_frame(socket_handle_t sock, uint8_t op, const uint8_t *payload, uint32_t len) {
  if (len <= 256u) {
    uint8_t buf[HEADER_LEN + 256u];
    encode_header(buf, op, len);
    if (len > 0) memcpy(buf + HEADER_LEN, payload, len);
    return sock_write_all(sock, buf, HEADER_LEN + len);
  }
  uint8_t hdr[HEADER_LEN];
  encode_header(hdr, op, len);
  if (sock_write_all(sock, hdr, HEADER_LEN) != 0) return -1;
  if (len > 0 && sock_write_all(sock, payload, len) != 0) return -1;
  return 0;
}

static int send_error_str(socket_handle_t sock, uint16_t code, const char *msg) {
  size_t msg_len = sc_strlen(msg);
  uint8_t hdr_code[HEADER_LEN + 2];
  encode_header(hdr_code, OP_ERROR, (uint32_t)(2u + msg_len));
  write_u16le(hdr_code + HEADER_LEN, code);
  if (sock_write_all(sock, hdr_code, sizeof(hdr_code)) != 0) return -1;
  if (msg_len > 0 && sock_write_all(sock, (const uint8_t *)msg, msg_len) != 0) return -1;
  return 0;
}

static int send_hello(socket_handle_t sock, uint32_t max_frame_size, const uint8_t token[TOKEN_LEN]) {
  const char *os_name = HOST_OS;
  const char *arch_name = HOST_ARCH;
  const char *lib_ext = HOST_LIB_EXT;
  size_t os_len = sc_strlen(os_name);
  size_t arch_len = sc_strlen(arch_name);
  size_t ext_len = sc_strlen(lib_ext);
  size_t total = TOKEN_LEN + 4 + 4 + 2 + os_len + 2 + arch_len + 2 + ext_len;

  uint8_t buf[128];
  if (total > sizeof(buf)) return -1;

  size_t pos = 0;
  memcpy(buf + pos, token, TOKEN_LEN);
  pos += TOKEN_LEN;
  write_u32le(buf + pos, MOONBIT_SIDECAR_ABI_VERSION);
  pos += 4;
  write_u32le(buf + pos, max_frame_size);
  pos += 4;
  write_u16le(buf + pos, (uint16_t)os_len);
  pos += 2;
  memcpy(buf + pos, os_name, os_len);
  pos += os_len;
  write_u16le(buf + pos, (uint16_t)arch_len);
  pos += 2;
  memcpy(buf + pos, arch_name, arch_len);
  pos += arch_len;
  write_u16le(buf + pos, (uint16_t)ext_len);
  pos += 2;
  memcpy(buf + pos, lib_ext, ext_len);
  pos += ext_len;

  return send_frame(sock, OP_HELLO, buf, (uint32_t)pos);
}

/* Blocking read used only during the initial LOAD handshake frame. */
static int sock_read_exact_blocking(socket_handle_t sock, uint8_t *buf, size_t n) {
  while (n > 0) {
    size_t got = 0;
    int rc = sock_read_some(sock, buf, n, &got);
    if (rc == SOCK_IO_OK) {
      buf += got;
      n -= got;
      continue;
    }
    if (rc == SOCK_IO_WOULD_BLOCK) {
      int pr = sock_poll_read(sock, -1);
      if (pr < 0) return -1;
      continue;
    }
    return -1;
  }
  return 0;
}

/* ========================================================================= */
/* Session context & plugin API implementation                               */
/* ========================================================================= */

static const uint8_t k_empty_payload = 0;

struct moonbit_sidecar_ctx {
  socket_handle_t sock;
  uint32_t max_frame_size;

  /* Exact-read RX state machine (never over-reads into user space). */
  uint8_t rx_hdr[HEADER_LEN];
  size_t rx_hdr_got;
  uint32_t rx_payload_len;
  size_t rx_payload_got;
  uint8_t *rx_buf; /* 16-byte aligned reusable payload buffer */
  size_t rx_cap;

  bool eof;
  bool failed;
  int fail_status;
};

static bool ctx_rx_ensure_cap(struct moonbit_sidecar_ctx *ctx, size_t need) {
  if (need <= ctx->rx_cap) return true;
  size_t cap = ctx->rx_cap ? ctx->rx_cap : 256u;
  while (cap < need) {
    if (cap > ((size_t)-1) / 2u) {
      cap = need;
      break;
    }
    cap *= 2u;
  }
  if (cap > ctx->max_frame_size) cap = ctx->max_frame_size;
  if (cap < need) cap = need;
  uint8_t *grown = (uint8_t *)sc_alloc_aligned16(cap);
  if (!grown) return false;
  if (ctx->rx_buf) sc_free_aligned16(ctx->rx_buf);
  ctx->rx_buf = grown;
  ctx->rx_cap = cap;
  return true;
}

static int ctx_fail(struct moonbit_sidecar_ctx *ctx, int status) {
  ctx->failed = true;
  ctx->fail_status = status;
  return status;
}

static int ctx_wait_readable(
    struct moonbit_sidecar_ctx *ctx,
    int32_t timeout_ms,
    bool has_deadline,
    uint64_t deadline_ms) {
  if (timeout_ms == 0) return MOONBIT_SIDECAR_WOULD_BLOCK;
  for (;;) {
    int32_t wait_ms = -1;
    if (has_deadline) {
      uint64_t now = monotonic_ms();
      if (now >= deadline_ms) return MOONBIT_SIDECAR_WOULD_BLOCK;
      uint64_t rem = deadline_ms - now;
      wait_ms = rem > 0x7FFFFFFFull ? 0x7FFFFFFF : (int32_t)rem;
    }
    int pr = sock_poll_read(ctx->sock, wait_ms);
    if (pr == 1) return MOONBIT_SIDECAR_OK;
    if (pr == 0) return MOONBIT_SIDECAR_WOULD_BLOCK;
    if (pr == 2) continue; /* EINTR */
    return ctx_fail(ctx, MOONBIT_SIDECAR_ERR_IO);
  }
}

static int ctx_recv(
    moonbit_sidecar_ctx_t *ctx,
    const uint8_t **out_data,
    size_t *out_len,
    int32_t timeout_ms) {
  if (!ctx || !out_data || !out_len) return MOONBIT_SIDECAR_ERR_INVALID;
  if (ctx->eof) return MOONBIT_SIDECAR_EOF;
  if (ctx->failed) return ctx->fail_status;

  bool has_deadline = (timeout_ms > 0);
  uint64_t deadline_ms = has_deadline ? (monotonic_ms() + (uint64_t)timeout_ms) : 0;

  for (;;) {
    /* Phase 1: read exact 8-byte frame header. */
    while (ctx->rx_hdr_got < HEADER_LEN) {
      size_t got = 0;
      int rc = sock_read_some(
          ctx->sock,
          ctx->rx_hdr + ctx->rx_hdr_got,
          HEADER_LEN - ctx->rx_hdr_got,
          &got);
      if (rc == SOCK_IO_OK) {
        ctx->rx_hdr_got += got;
        continue;
      }
      if (rc == SOCK_IO_EOF) {
        if (ctx->rx_hdr_got == 0) {
          ctx->eof = true;
          return MOONBIT_SIDECAR_EOF;
        }
        return ctx_fail(ctx, MOONBIT_SIDECAR_ERR_PROTOCOL);
      }
      if (rc == SOCK_IO_WOULD_BLOCK) {
        int wr = ctx_wait_readable(ctx, timeout_ms, has_deadline, deadline_ms);
        if (wr != MOONBIT_SIDECAR_OK) return wr;
        continue;
      }
      return ctx_fail(ctx, MOONBIT_SIDECAR_ERR_IO);
    }

    /* Header just completed: validate and prepare payload read. */
    if (ctx->rx_payload_got == 0 && ctx->rx_payload_len == 0) {
      uint8_t ver = ctx->rx_hdr[0];
      uint8_t op = ctx->rx_hdr[1];
      uint32_t length = read_u32le(ctx->rx_hdr + 4);

      if (ver != PROTOCOL_VERSION || op != OP_DATA) {
        send_error_str(ctx->sock, ERR_INVALID_FRAME, "invalid protocol version or unexpected opcode");
        return ctx_fail(ctx, MOONBIT_SIDECAR_ERR_PROTOCOL);
      }
      if (length > ctx->max_frame_size) {
        send_error_str(ctx->sock, ERR_FRAME_TOO_LARGE, "DATA frame exceeds max_frame_size");
        return ctx_fail(ctx, MOONBIT_SIDECAR_ERR_TOO_LARGE);
      }
      if (length == 0) {
        ctx->rx_hdr_got = 0;
        *out_data = &k_empty_payload;
        *out_len = 0;
        return MOONBIT_SIDECAR_OK;
      }
      if (!ctx_rx_ensure_cap(ctx, length)) {
        send_error_str(ctx->sock, ERR_FRAME_TOO_LARGE, "out of memory receiving frame");
        return ctx_fail(ctx, MOONBIT_SIDECAR_ERR_OOM);
      }
      ctx->rx_payload_len = length;
    }

    /* Phase 2: read exact payload bytes. */
    while (ctx->rx_payload_got < ctx->rx_payload_len) {
      size_t got = 0;
      int rc = sock_read_some(
          ctx->sock,
          ctx->rx_buf + ctx->rx_payload_got,
          ctx->rx_payload_len - ctx->rx_payload_got,
          &got);
      if (rc == SOCK_IO_OK) {
        ctx->rx_payload_got += got;
        continue;
      }
      if (rc == SOCK_IO_EOF) {
        return ctx_fail(ctx, MOONBIT_SIDECAR_ERR_PROTOCOL);
      }
      if (rc == SOCK_IO_WOULD_BLOCK) {
        int wr = ctx_wait_readable(ctx, timeout_ms, has_deadline, deadline_ms);
        if (wr != MOONBIT_SIDECAR_OK) return wr;
        continue;
      }
      return ctx_fail(ctx, MOONBIT_SIDECAR_ERR_IO);
    }

    /* Complete frame received! */
    size_t len = ctx->rx_payload_len;
    ctx->rx_hdr_got = 0;
    ctx->rx_payload_len = 0;
    ctx->rx_payload_got = 0;
    *out_data = ctx->rx_buf;
    *out_len = len;
    return MOONBIT_SIDECAR_OK;
  }
}

static int ctx_send(
    moonbit_sidecar_ctx_t *ctx,
    const uint8_t *data,
    size_t len) {
  if (!ctx) return MOONBIT_SIDECAR_ERR_INVALID;
  if (len > 0 && !data) return MOONBIT_SIDECAR_ERR_INVALID;
  if (ctx->failed) return ctx->fail_status;
  if (len > ctx->max_frame_size) return MOONBIT_SIDECAR_ERR_TOO_LARGE;

  if (send_frame(ctx->sock, OP_DATA, data, (uint32_t)len) != 0) {
    return ctx_fail(ctx, MOONBIT_SIDECAR_ERR_IO);
  }
  return MOONBIT_SIDECAR_OK;
}

/* ========================================================================= */
/* Single-plugin LOAD handshake & execution                                  */
/* ========================================================================= */

static bool load_single_plugin(
    const char *path,
    size_t path_len,
    lib_handle_t *out_handle,
    moonbit_sidecar_main_fn_t *out_main,
    char *err_buf,
    size_t err_cap) {
  struct str_buf sb = { err_buf, 0, err_cap };
  err_buf[0] = '\0';

  lib_handle_t handle;
  if (!lib_open(path, path_len, &handle, err_buf, err_cap)) {
    return false;
  }

  moonbit_sidecar_plugin_entry_fn_t entry_fn =
      (moonbit_sidecar_plugin_entry_fn_t)(uintptr_t)lib_sym(handle, "moonbit_sidecar_plugin");
  if (!entry_fn) {
    lib_close(handle);
    sb_append(&sb, "missing required symbol 'moonbit_sidecar_plugin'");
    return false;
  }

  const moonbit_sidecar_plugin_t *plugin = entry_fn();
  if (!plugin) {
    lib_close(handle);
    sb_append(&sb, "moonbit_sidecar_plugin returned NULL");
    return false;
  }

  if (plugin->abi_version != MOONBIT_SIDECAR_ABI_VERSION) {
    lib_close(handle);
    sb_append(&sb, "unsupported plugin abi_version ");
    sb_append_u64(&sb, plugin->abi_version);
    sb_append(&sb, " (expected ");
    sb_append_u64(&sb, MOONBIT_SIDECAR_ABI_VERSION);
    sb_append(&sb, ")");
    return false;
  }

  if (plugin->struct_size < sizeof(moonbit_sidecar_plugin_t)) {
    lib_close(handle);
    sb_append(&sb, "invalid moonbit_sidecar_plugin_t struct_size ");
    sb_append_u64(&sb, plugin->struct_size);
    sb_append(&sb, " (minimum ");
    sb_append_u64(&sb, sizeof(moonbit_sidecar_plugin_t));
    sb_append(&sb, ")");
    return false;
  }

  if (!plugin->main) {
    lib_close(handle);
    sb_append(&sb, "moonbit_sidecar_plugin.main is NULL");
    return false;
  }

  *out_handle = handle;
  *out_main = plugin->main;
  return true;
}

static int server_run(socket_handle_t sock, uint32_t max_frame_size, const uint8_t token[TOKEN_LEN]) {
  if (send_hello(sock, max_frame_size, token) != 0) return 1;

  /* Expect exactly one LOAD frame containing the UTF-8 shared library path. */
  uint8_t hdr[HEADER_LEN];
  if (sock_read_exact_blocking(sock, hdr, HEADER_LEN) != 0) return 0;

  uint8_t ver = hdr[0];
  uint8_t op = hdr[1];
  uint32_t length = read_u32le(hdr + 4);

  if (ver != PROTOCOL_VERSION || op != OP_LOAD) {
    send_error_str(sock, ERR_INVALID_FRAME, "expected LOAD frame after HELLO");
    return 1;
  }
  if (length == 0) {
    send_error_str(sock, ERR_INVALID_FRAME, "LOAD path must not be empty");
    return 1;
  }
  if (length > max_frame_size) {
    send_error_str(sock, ERR_FRAME_TOO_LARGE, "LOAD path exceeds max_frame_size");
    return 1;
  }

  char *path = (char *)sc_malloc(length);
  if (!path) {
    send_error_str(sock, ERR_FRAME_TOO_LARGE, "out of memory loading library");
    return 1;
  }
  if (sock_read_exact_blocking(sock, (uint8_t *)path, length) != 0) {
    sc_free(path);
    return 1;
  }

  lib_handle_t lib_handle;
  moonbit_sidecar_main_fn_t main_fn = NULL;
  char err_buf[512];
  if (!load_single_plugin(path, length, &lib_handle, &main_fn, err_buf, sizeof(err_buf))) {
    sc_free(path);
    send_error_str(sock, ERR_LOAD_FAILED, err_buf);
    return 1;
  }
  sc_free(path);

  if (send_frame(sock, OP_LOADED, NULL, 0) != 0) {
    lib_close(lib_handle);
    return 1;
  }

  struct moonbit_sidecar_ctx ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.sock = sock;
  ctx.max_frame_size = max_frame_size;

  const moonbit_sidecar_api_t api = {
    .abi_version = MOONBIT_SIDECAR_ABI_VERSION,
    .struct_size = (uint32_t)sizeof(moonbit_sidecar_api_t),
    .max_frame_size = max_frame_size,
    ._reserved = 0,
    .socket = (intptr_t)sock,
    .recv = ctx_recv,
    .send = ctx_send,
  };

  int32_t exit_code = main_fn(&api, &ctx);

  if (ctx.rx_buf) sc_free_aligned16(ctx.rx_buf);
  lib_close(lib_handle);
  return (int)exit_code;
}

/* ========================================================================= */
/* Configuration parsing & entry points                                      */
/* ========================================================================= */

static bool parse_u32(const char *s, uint32_t *out) {
  if (!s || !s[0]) return false;
  uint64_t acc = 0;
  for (size_t i = 0; s[i]; i++) {
    if (s[i] < '0' || s[i] > '9') return false;
    acc = acc * 10u + (uint64_t)(s[i] - '0');
    if (acc > 0xFFFFFFFFull) return false;
  }
  *out = (uint32_t)acc;
  return true;
}

static int hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static bool parse_hex_token(const char *hex, uint8_t out[TOKEN_LEN]) {
  if (!hex || sc_strlen(hex) != TOKEN_LEN * 2) return false;
  for (size_t i = 0; i < TOKEN_LEN; i++) {
    int hi = hex_nibble(hex[i * 2]);
    int lo = hex_nibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return true;
}

static int run_server_main(
    const char *env_port,
    const char *env_token,
    const char *env_max_frame) {
  uint32_t port_u32 = 0;
  if (!parse_u32(env_port, &port_u32) || port_u32 == 0 || port_u32 > 65535u) {
    return 1;
  }

  uint8_t token[TOKEN_LEN];
  if (!parse_hex_token(env_token, token)) return 1;

  uint32_t max_frame_size = DEFAULT_MAX_FRAME_SIZE;
  if (env_max_frame && env_max_frame[0]) {
    if (!parse_u32(env_max_frame, &max_frame_size)) return 1;
  }

  socket_handle_t sock = connect_loopback((uint16_t)port_u32);
  if (sock == INVALID_SOCK) return 1;

  int rc = server_run(sock, max_frame_size, token);
  sock_shutdown_write(sock);
  sock_close(sock);
  return rc;
}

#if defined(_WIN32)

static const char *win_take_env(const char *name, char *buf, DWORD cap) {
  DWORD n = GetEnvironmentVariableA(name, buf, cap);
  SetEnvironmentVariableA(name, NULL);
  return (n > 0 && n < cap) ? buf : NULL;
}

static int sidecar_win_main(void) {
  g_heap = GetProcessHeap();
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;

  char port_buf[16];
  char token_buf[128];
  char max_frame_buf[32];
  const char *env_port = win_take_env("SIDECAR_PORT", port_buf, (DWORD)sizeof(port_buf));
  const char *env_token = win_take_env("SIDECAR_TOKEN", token_buf, (DWORD)sizeof(token_buf));
  const char *env_max_frame = win_take_env("SIDECAR_MAX_FRAME_SIZE", max_frame_buf, (DWORD)sizeof(max_frame_buf));

  int rc = run_server_main(env_port, env_token, env_max_frame);
  WSACleanup();
  return rc;
}

void mainCRTStartup(void) {
  ExitProcess((UINT)sidecar_win_main());
}

#else

static const char *posix_take_env(const char *name, char *buf, size_t cap) {
  const char *val = getenv(name);
  if (!val) return NULL;
  size_t len = sc_strlen(val);
  if (len == 0 || len >= cap) {
    unsetenv(name);
    return NULL;
  }
  memcpy(buf, val, len + 1);
  unsetenv(name);
  return buf;
}

int main(void) {
  signal(SIGPIPE, SIG_IGN);
  char port_buf[16];
  char token_buf[128];
  char max_frame_buf[32];
  const char *env_port = posix_take_env("SIDECAR_PORT", port_buf, sizeof(port_buf));
  const char *env_token = posix_take_env("SIDECAR_TOKEN", token_buf, sizeof(token_buf));
  const char *env_max_frame = posix_take_env("SIDECAR_MAX_FRAME_SIZE", max_frame_buf, sizeof(max_frame_buf));
  return run_server_main(env_port, env_token, env_max_frame);
}

#endif
