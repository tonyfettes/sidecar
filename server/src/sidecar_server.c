/*
 * Minimal cross-platform sidecar RPC server in C11.
 *
 * POSIX (macOS / Linux): dynamically links libc / pthread / dl via `zig cc -Os -s`.
 * Windows (x86_64): compiled with `-Os -fno-builtin` and linked with
 * `-nostdlib -s -Wl,-e,mainCRTStartup -Wl,--subsystem,console -lkernel32 -lws2_32`
 * (zero CRT overhead).
 */

#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "moonbit_sidecar.h"

#include <stdatomic.h>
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
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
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
/* Protocol constants                                                        */
/* ========================================================================= */

#define PROTOCOL_VERSION 1u
#define HEADER_LEN 12u
#define TOKEN_LEN 32u
#define DEFAULT_MAX_FRAME_SIZE (16u * 1024u * 1024u)

enum {
  OP_HELLO = 0x01,
  OP_LOAD = 0x02,
  OP_LOADED = 0x03,
  OP_UNLOAD = 0x04,
  OP_UNLOADED = 0x05,
  OP_FIND = 0x06,
  OP_FOUND = 0x07,
  OP_CALL = 0x08,
  OP_CALLED = 0x09,
  OP_CANCEL = 0x0A,
  OP_ERROR = 0xFF,
};

enum {
  ERR_INVALID_FRAME = 0x0001,
  ERR_LIB_LOAD_FAILED = 0x0002,
  ERR_INVALID_LIB_ID = 0x0003,
  ERR_LIB_BUSY = 0x0004,
  ERR_SYMBOL_NOT_FOUND = 0x0005,
  ERR_INVALID_FUNC_ID = 0x0006,
  ERR_FRAME_TOO_LARGE = 0x0007,
  ERR_CANCELLED = 0x0008,
  ERR_UNSUPPORTED = 0x0009,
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

static int sc_memcmp(const void *a, const void *b, size_t n) {
  const uint8_t *pa = (const uint8_t *)a;
  const uint8_t *pb = (const uint8_t *)b;
  for (size_t i = 0; i < n; i++) {
    if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
  }
  return 0;
}

static HANDLE g_heap = NULL;

static void *sc_malloc(size_t n) {
  return HeapAlloc(g_heap, 0, n ? n : 1);
}

static void *sc_calloc(size_t count, size_t size) {
  if (size != 0 && count > (size_t)-1 / size) return NULL;
  size_t total = count * size;
  return HeapAlloc(g_heap, HEAP_ZERO_MEMORY, total ? total : 1);
}

static void *sc_realloc(void *ptr, size_t n) {
  if (!ptr) return sc_malloc(n);
  return HeapReAlloc(g_heap, 0, ptr, n ? n : 1);
}

static void sc_free(void *ptr) {
  if (ptr) HeapFree(g_heap, 0, ptr);
}

/* On 64-bit Windows, HeapAlloc is 16-byte aligned; on 32-bit we'd over-alloc,
 * so keep a portable explicit 16-byte aligned wrapper for plugin input buffers. */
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
static int sc_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
static void *sc_malloc(size_t n) { return malloc(n ? n : 1); }
static void *sc_calloc(size_t count, size_t size) { return calloc(count ? count : 1, size ? size : 1); }
static void *sc_realloc(void *ptr, size_t n) { return realloc(ptr, n ? n : 1); }
static void sc_free(void *ptr) { free(ptr); }

static void *sc_alloc_aligned16(size_t n) {
  void *p = NULL;
  if (posix_memalign(&p, 16, n ? n : 1) != 0) return NULL;
  return p;
}

static void sc_free_aligned16(void *ptr) { free(ptr); }

#endif

static bool sc_streq(const char *a, const char *b) {
  size_t la = sc_strlen(a);
  size_t lb = sc_strlen(b);
  return la == lb && sc_memcmp(a, b, la) == 0;
}

static char *sc_strndup(const char *s, size_t n) {
  char *out = (char *)sc_malloc(n + 1);
  if (!out) return NULL;
  if (n > 0) memcpy(out, s, n);
  out[n] = '\0';
  return out;
}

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

static void sb_append_i32(struct str_buf *sb, int32_t v) {
  if (v < 0) {
    sb_append_n(sb, "-", 1);
    uint64_t mag = (uint64_t)(-(int64_t)v);
    sb_append_u64(sb, mag);
  } else {
    sb_append_u64(sb, (uint64_t)v);
  }
}

/* ========================================================================= */
/* Platform synchronization, threading, sockets, and dynamic libraries       */
/* ========================================================================= */

#if defined(_WIN32)

typedef SRWLOCK sc_mutex_t;
typedef CONDITION_VARIABLE sc_cond_t;
typedef SOCKET socket_handle_t;
typedef HMODULE lib_handle_t;
#define INVALID_SOCK INVALID_SOCKET

static void mutex_init(sc_mutex_t *m) { InitializeSRWLock(m); }
static void mutex_lock(sc_mutex_t *m) { AcquireSRWLockExclusive(m); }
static void mutex_unlock(sc_mutex_t *m) { ReleaseSRWLockExclusive(m); }
static void cond_init(sc_cond_t *c) { InitializeConditionVariable(c); }
static void cond_wait(sc_cond_t *c, sc_mutex_t *m) { SleepConditionVariableSRW(c, m, INFINITE, 0); }
static void cond_broadcast(sc_cond_t *c) { WakeAllConditionVariable(c); }

struct win_thread_start {
  void (*fn)(void *);
  void *arg;
};

static DWORD WINAPI win_thread_trampoline(LPVOID param) {
  struct win_thread_start *st = (struct win_thread_start *)param;
  void (*fn)(void *) = st->fn;
  void *arg = st->arg;
  sc_free(st);
  fn(arg);
  return 0;
}

static bool spawn_detached_thread(void (*fn)(void *), void *arg) {
  struct win_thread_start *st = (struct win_thread_start *)sc_malloc(sizeof(struct win_thread_start));
  if (!st) return false;
  st->fn = fn;
  st->arg = arg;
  HANDLE h = CreateThread(NULL, 0, win_thread_trampoline, st, 0, NULL);
  if (!h) {
    sc_free(st);
    return false;
  }
  CloseHandle(h);
  return true;
}

static int sock_read_all(socket_handle_t s, uint8_t *buf, size_t n) {
  while (n > 0) {
    int chunk = n > 0x40000000u ? 0x40000000 : (int)n;
    int r = recv(s, (char *)buf, chunk, 0);
    if (r <= 0) return -1;
    buf += (size_t)r;
    n -= (size_t)r;
  }
  return 0;
}

static int sock_write_all(socket_handle_t s, const uint8_t *buf, size_t n) {
  while (n > 0) {
    int chunk = n > 0x40000000u ? 0x40000000 : (int)n;
    int w = send(s, (const char *)buf, chunk, 0);
    if (w <= 0) return -1;
    buf += (size_t)w;
    n -= (size_t)w;
  }
  return 0;
}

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

typedef pthread_mutex_t sc_mutex_t;
typedef pthread_cond_t sc_cond_t;
typedef int socket_handle_t;
typedef void *lib_handle_t;
#define INVALID_SOCK (-1)

static void mutex_init(sc_mutex_t *m) { pthread_mutex_init(m, NULL); }
static void mutex_lock(sc_mutex_t *m) { pthread_mutex_lock(m); }
static void mutex_unlock(sc_mutex_t *m) { pthread_mutex_unlock(m); }
static void cond_init(sc_cond_t *c) { pthread_cond_init(c, NULL); }
static void cond_wait(sc_cond_t *c, sc_mutex_t *m) { pthread_cond_wait(c, m); }
static void cond_broadcast(sc_cond_t *c) { pthread_cond_broadcast(c); }

struct posix_thread_start {
  void (*fn)(void *);
  void *arg;
};

static void *posix_thread_trampoline(void *param) {
  struct posix_thread_start *st = (struct posix_thread_start *)param;
  void (*fn)(void *) = st->fn;
  void *arg = st->arg;
  sc_free(st);
  fn(arg);
  return NULL;
}

static bool spawn_detached_thread(void (*fn)(void *), void *arg) {
  struct posix_thread_start *st = (struct posix_thread_start *)sc_malloc(sizeof(struct posix_thread_start));
  if (!st) return false;
  st->fn = fn;
  st->arg = arg;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_t tid;
  int rc = pthread_create(&tid, &attr, posix_thread_trampoline, st);
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    sc_free(st);
    return false;
  }
  return true;
}

static int sock_read_all(socket_handle_t s, uint8_t *buf, size_t n) {
  while (n > 0) {
    ssize_t r = read(s, buf, n);
    if (r < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (r == 0) return -1;
    buf += (size_t)r;
    n -= (size_t)r;
  }
  return 0;
}

static int sock_write_all(socket_handle_t s, const uint8_t *buf, size_t n) {
  while (n > 0) {
    ssize_t w = write(s, buf, n);
    if (w < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (w == 0) return -1;
    buf += (size_t)w;
    n -= (size_t)w;
  }
  return 0;
}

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
/* Library & Function Registry                                               */
/* ========================================================================= */

struct export_slot {
  char *name;
  size_t name_len;
  moonbit_sidecar_fn_t fn;
};

struct lib_entry {
  uint32_t id;
  lib_handle_t handle;
  moonbit_sidecar_deinit_fn_t deinit_fn;
  struct export_slot *exports;
  size_t export_count;
  size_t active_calls;
  bool unloading;
  struct lib_entry *next;
};

struct func_entry {
  uint32_t id;
  uint32_t lib_id;
  moonbit_sidecar_fn_t fn;
  struct func_entry *next;
};

struct registry {
  sc_mutex_t mutex;
  sc_cond_t cond;
  uint32_t next_lib_id;
  uint32_t next_func_id;
  struct lib_entry *libs;
  struct func_entry *funcs;
};

static void registry_init(struct registry *reg) {
  mutex_init(&reg->mutex);
  cond_init(&reg->cond);
  reg->next_lib_id = 1;
  reg->next_func_id = 1;
  reg->libs = NULL;
  reg->funcs = NULL;
}

static struct lib_entry *registry_find_lib_locked(struct registry *reg, uint32_t lib_id) {
  for (struct lib_entry *e = reg->libs; e; e = e->next) {
    if (e->id == lib_id) return e;
  }
  return NULL;
}

static struct func_entry *registry_find_func_locked(struct registry *reg, uint32_t func_id) {
  for (struct func_entry *f = reg->funcs; f; f = f->next) {
    if (f->id == func_id) return f;
  }
  return NULL;
}

static uint32_t registry_alloc_lib_id_locked(struct registry *reg) {
  for (;;) {
    uint32_t id = reg->next_lib_id;
    reg->next_lib_id += 1;
    if (reg->next_lib_id == 0) reg->next_lib_id = 1;
    if (!registry_find_lib_locked(reg, id)) return id;
  }
}

static uint32_t registry_alloc_func_id_locked(struct registry *reg) {
  for (;;) {
    uint32_t id = reg->next_func_id;
    reg->next_func_id += 1;
    if (reg->next_func_id == 0) reg->next_func_id = 1;
    if (!registry_find_func_locked(reg, id)) return id;
  }
}

static void free_export_slots(struct export_slot *slots, size_t count) {
  if (!slots) return;
  for (size_t i = 0; i < count; i++) sc_free(slots[i].name);
  sc_free(slots);
}

static void free_lib_entry(struct lib_entry *e) {
  if (!e) return;
  free_export_slots(e->exports, e->export_count);
  sc_free(e);
}

static void registry_remove_funcs_for_lib_locked(struct registry *reg, uint32_t lib_id) {
  struct func_entry **pp = &reg->funcs;
  while (*pp) {
    struct func_entry *cur = *pp;
    if (cur->lib_id == lib_id) {
      *pp = cur->next;
      sc_free(cur);
    } else {
      pp = &cur->next;
    }
  }
}

static bool registry_load(
    struct registry *reg,
    const char *path,
    size_t path_len,
    uint32_t *out_lib_id,
    char *err_buf,
    size_t err_cap,
    uint16_t *out_err_code) {
  struct str_buf sb = { err_buf, 0, err_cap };
  err_buf[0] = '\0';
  *out_err_code = ERR_LIB_LOAD_FAILED;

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

  struct export_slot *slots = NULL;
  size_t count = plugin->export_count;
  if (count > 0) {
    if (!plugin->exports) {
      lib_close(handle);
      sb_append(&sb, "moonbit_sidecar_plugin exports is NULL with non-zero export_count");
      return false;
    }
    slots = (struct export_slot *)sc_calloc(count, sizeof(struct export_slot));
    if (!slots) {
      lib_close(handle);
      *out_err_code = ERR_FRAME_TOO_LARGE;
      sb_append(&sb, "out of memory loading library");
      return false;
    }
    for (size_t i = 0; i < count; i++) {
      const moonbit_sidecar_export_t *exp = &plugin->exports[i];
      if (!exp->name) {
        free_export_slots(slots, count);
        lib_close(handle);
        sb_append(&sb, "export entry ");
        sb_append_u64(&sb, i);
        sb_append(&sb, " has NULL name");
        return false;
      }
      size_t name_len = sc_strlen(exp->name);
      if (name_len == 0) {
        free_export_slots(slots, count);
        lib_close(handle);
        sb_append(&sb, "export entry ");
        sb_append_u64(&sb, i);
        sb_append(&sb, " has empty name");
        return false;
      }
      if (!exp->fn) {
        free_export_slots(slots, count);
        lib_close(handle);
        sb_append(&sb, "export '");
        sb_append_n(&sb, exp->name, name_len);
        sb_append(&sb, "' has NULL function pointer");
        return false;
      }
      for (size_t j = 0; j < i; j++) {
        if (slots[j].name_len == name_len && sc_memcmp(slots[j].name, exp->name, name_len) == 0) {
          free_export_slots(slots, count);
          lib_close(handle);
          sb_append(&sb, "duplicate exported function '");
          sb_append_n(&sb, exp->name, name_len);
          sb_append(&sb, "'");
          return false;
        }
      }
      slots[i].name = sc_strndup(exp->name, name_len);
      if (!slots[i].name) {
        free_export_slots(slots, count);
        lib_close(handle);
        *out_err_code = ERR_FRAME_TOO_LARGE;
        sb_append(&sb, "out of memory loading library");
        return false;
      }
      slots[i].name_len = name_len;
      slots[i].fn = exp->fn;
    }
  }

  struct lib_entry *entry = (struct lib_entry *)sc_calloc(1, sizeof(struct lib_entry));
  if (!entry) {
    free_export_slots(slots, count);
    lib_close(handle);
    *out_err_code = ERR_FRAME_TOO_LARGE;
    sb_append(&sb, "out of memory loading library");
    return false;
  }

  if (plugin->init) {
    int32_t rc = plugin->init();
    if (rc != 0) {
      sc_free(entry);
      free_export_slots(slots, count);
      lib_close(handle);
      sb_append(&sb, "moonbit_sidecar_plugin.init returned ");
      sb_append_i32(&sb, rc);
      return false;
    }
  }

  mutex_lock(&reg->mutex);
  uint32_t lib_id = registry_alloc_lib_id_locked(reg);
  entry->id = lib_id;
  entry->handle = handle;
  entry->deinit_fn = plugin->deinit;
  entry->exports = slots;
  entry->export_count = count;
  entry->next = reg->libs;
  reg->libs = entry;
  mutex_unlock(&reg->mutex);

  *out_lib_id = lib_id;
  return true;
}

enum {
  FIND_OK = 0,
  FIND_INVALID_LIB = 1,
  FIND_SYMBOL_NOT_FOUND = 2,
  FIND_OOM = 3,
};

static int registry_find(
    struct registry *reg,
    uint32_t lib_id,
    const char *symbol,
    size_t symbol_len,
    uint32_t *out_func_id) {
  mutex_lock(&reg->mutex);
  struct lib_entry *lib = registry_find_lib_locked(reg, lib_id);
  if (!lib || lib->unloading) {
    mutex_unlock(&reg->mutex);
    return FIND_INVALID_LIB;
  }

  moonbit_sidecar_fn_t fn = NULL;
  for (size_t i = 0; i < lib->export_count; i++) {
    if (lib->exports[i].name_len == symbol_len &&
        sc_memcmp(lib->exports[i].name, symbol, symbol_len) == 0) {
      fn = lib->exports[i].fn;
      break;
    }
  }
  if (!fn) {
    mutex_unlock(&reg->mutex);
    return FIND_SYMBOL_NOT_FOUND;
  }

  struct func_entry *fe = (struct func_entry *)sc_malloc(sizeof(struct func_entry));
  if (!fe) {
    mutex_unlock(&reg->mutex);
    return FIND_OOM;
  }
  uint32_t func_id = registry_alloc_func_id_locked(reg);
  fe->id = func_id;
  fe->lib_id = lib_id;
  fe->fn = fn;
  fe->next = reg->funcs;
  reg->funcs = fe;
  mutex_unlock(&reg->mutex);

  *out_func_id = func_id;
  return FIND_OK;
}

static bool registry_acquire_call(
    struct registry *reg,
    uint32_t func_id,
    uint32_t *out_lib_id,
    moonbit_sidecar_fn_t *out_fn) {
  mutex_lock(&reg->mutex);
  struct func_entry *fe = registry_find_func_locked(reg, func_id);
  if (!fe) {
    mutex_unlock(&reg->mutex);
    return false;
  }
  struct lib_entry *lib = registry_find_lib_locked(reg, fe->lib_id);
  if (!lib || lib->unloading) {
    mutex_unlock(&reg->mutex);
    return false;
  }
  lib->active_calls += 1;
  *out_lib_id = fe->lib_id;
  *out_fn = fe->fn;
  mutex_unlock(&reg->mutex);
  return true;
}

static void registry_release_call(struct registry *reg, uint32_t lib_id) {
  mutex_lock(&reg->mutex);
  struct lib_entry *lib = registry_find_lib_locked(reg, lib_id);
  if (lib && lib->active_calls > 0) {
    lib->active_calls -= 1;
    if (lib->active_calls == 0 && lib->unloading) {
      cond_broadcast(&reg->cond);
    }
  }
  mutex_unlock(&reg->mutex);
}

static bool registry_unload(struct registry *reg, uint32_t lib_id) {
  mutex_lock(&reg->mutex);
  struct lib_entry *lib = registry_find_lib_locked(reg, lib_id);
  if (!lib || lib->unloading) {
    mutex_unlock(&reg->mutex);
    return false;
  }
  lib->unloading = true;
  registry_remove_funcs_for_lib_locked(reg, lib_id);

  while (lib->active_calls > 0) {
    cond_wait(&reg->cond, &reg->mutex);
  }

  struct lib_entry **pp = &reg->libs;
  while (*pp) {
    if (*pp == lib) {
      *pp = lib->next;
      break;
    }
    pp = &(*pp)->next;
  }
  mutex_unlock(&reg->mutex);

  if (lib->deinit_fn) lib->deinit_fn();
  lib_close(lib->handle);
  free_lib_entry(lib);
  return true;
}

static void registry_close_all(struct registry *reg) {
  mutex_lock(&reg->mutex);
  while (reg->funcs) {
    struct func_entry *f = reg->funcs;
    reg->funcs = f->next;
    sc_free(f);
  }
  for (struct lib_entry *e = reg->libs; e; e = e->next) {
    e->unloading = true;
  }
  for (;;) {
    bool any_active = false;
    for (struct lib_entry *e = reg->libs; e; e = e->next) {
      if (e->active_calls > 0) {
        any_active = true;
        break;
      }
    }
    if (!any_active) break;
    cond_wait(&reg->cond, &reg->mutex);
  }
  struct lib_entry *list = reg->libs;
  reg->libs = NULL;
  mutex_unlock(&reg->mutex);

  while (list) {
    struct lib_entry *next = list->next;
    if (list->deinit_fn) list->deinit_fn();
    lib_close(list->handle);
    free_lib_entry(list);
    list = next;
  }
}

/* ========================================================================= */
/* Per-call output buffer & C plugin API table                               */
/* ========================================================================= */

struct moonbit_sidecar_ctx {
  uint32_t max_frame_size;
  const atomic_bool *closing_flag;
  atomic_bool cancelled;
  uint8_t *out_buf; /* first HEADER_LEN bytes reserved for CALLED header */
  size_t out_len;
  size_t out_cap;
  size_t reserved_cap;
  bool overflowed;
};

static bool ctx_ensure_cap(struct moonbit_sidecar_ctx *st, size_t need) {
  if (need <= st->out_cap) return true;
  size_t cap = st->out_cap ? st->out_cap : 256u;
  while (cap < need) {
    if (cap > ((size_t)-1) / 2u) {
      cap = need;
      break;
    }
    cap *= 2u;
  }
  uint8_t *grown = (uint8_t *)sc_realloc(st->out_buf, cap);
  if (!grown) return false;
  st->out_buf = grown;
  st->out_cap = cap;
  return true;
}

static int ctx_write(moonbit_sidecar_ctx_t *ctx, const uint8_t *data, size_t len) {
  ctx->reserved_cap = 0;
  if (len == 0) return 0;
  size_t cur = ctx->out_len - HEADER_LEN;
  if (len > ctx->max_frame_size || cur > ctx->max_frame_size - len) {
    ctx->overflowed = true;
    return -1;
  }
  if (!ctx_ensure_cap(ctx, ctx->out_len + len)) {
    ctx->overflowed = true;
    return -1;
  }
  memcpy(ctx->out_buf + ctx->out_len, data, len);
  ctx->out_len += len;
  return 0;
}

static uint8_t *ctx_reserve(moonbit_sidecar_ctx_t *ctx, size_t cap) {
  ctx->reserved_cap = 0;
  size_t cur = ctx->out_len - HEADER_LEN;
  if (cap > ctx->max_frame_size || cur > ctx->max_frame_size - cap) {
    ctx->overflowed = true;
    return NULL;
  }
  if (!ctx_ensure_cap(ctx, ctx->out_len + cap)) {
    ctx->overflowed = true;
    return NULL;
  }
  ctx->reserved_cap = cap;
  return ctx->out_buf + ctx->out_len;
}

static int ctx_commit(moonbit_sidecar_ctx_t *ctx, size_t written_len) {
  if (written_len > ctx->reserved_cap) return -1;
  ctx->out_len += written_len;
  ctx->reserved_cap = 0;
  return 0;
}

static void ctx_reset(moonbit_sidecar_ctx_t *ctx) {
  ctx->out_len = HEADER_LEN;
  ctx->reserved_cap = 0;
  ctx->overflowed = false;
}

static bool ctx_is_cancelled(moonbit_sidecar_ctx_t *ctx) {
  return atomic_load_explicit(&ctx->cancelled, memory_order_acquire) ||
         atomic_load_explicit(ctx->closing_flag, memory_order_acquire);
}

static const moonbit_sidecar_api_t g_sidecar_api = {
  .abi_version = MOONBIT_SIDECAR_ABI_VERSION,
  .struct_size = (uint32_t)sizeof(moonbit_sidecar_api_t),
  .write = ctx_write,
  .reserve = ctx_reserve,
  .commit = ctx_commit,
  .reset = ctx_reset,
  .is_cancelled = ctx_is_cancelled,
};

/* ========================================================================= */
/* Server & worker tasks                                                     */
/* ========================================================================= */

struct server {
  socket_handle_t sock;
  uint32_t max_frame_size;
  sc_mutex_t write_mutex;
  struct registry registry;
  atomic_bool closing;
  sc_mutex_t workers_mutex;
  sc_cond_t workers_cond;
  size_t active_workers;
};

static void encode_header(uint8_t out[HEADER_LEN], uint8_t op, uint32_t req_id, uint32_t length) {
  out[0] = PROTOCOL_VERSION;
  out[1] = op;
  write_u16le(out + 2, 0);
  write_u32le(out + 4, req_id);
  write_u32le(out + 8, length);
}

static int server_send_raw(struct server *srv, const uint8_t *buf, size_t len) {
  mutex_lock(&srv->write_mutex);
  int rc = sock_write_all(srv->sock, buf, len);
  mutex_unlock(&srv->write_mutex);
  return rc;
}

static int server_send_frame(struct server *srv, uint8_t op, uint32_t req_id, const uint8_t *payload, uint32_t len) {
  if (len <= 256u) {
    uint8_t buf[HEADER_LEN + 256u];
    encode_header(buf, op, req_id, len);
    if (len > 0) memcpy(buf + HEADER_LEN, payload, len);
    return server_send_raw(srv, buf, HEADER_LEN + len);
  }
  uint8_t hdr[HEADER_LEN];
  encode_header(hdr, op, req_id, len);
  mutex_lock(&srv->write_mutex);
  int rc = sock_write_all(srv->sock, hdr, HEADER_LEN);
  if (rc == 0 && len > 0) rc = sock_write_all(srv->sock, payload, len);
  mutex_unlock(&srv->write_mutex);
  return rc;
}

static int server_send_error(struct server *srv, uint32_t req_id, uint16_t code, const char *msg, size_t msg_len) {
  uint8_t hdr_code[HEADER_LEN + 2];
  encode_header(hdr_code, OP_ERROR, req_id, (uint32_t)(2u + msg_len));
  write_u16le(hdr_code + HEADER_LEN, code);
  mutex_lock(&srv->write_mutex);
  int rc = sock_write_all(srv->sock, hdr_code, sizeof(hdr_code));
  if (rc == 0 && msg_len > 0) rc = sock_write_all(srv->sock, (const uint8_t *)msg, msg_len);
  mutex_unlock(&srv->write_mutex);
  return rc;
}

static int server_send_error_str(struct server *srv, uint32_t req_id, uint16_t code, const char *msg) {
  return server_send_error(srv, req_id, code, msg, sc_strlen(msg));
}

static void worker_begin(struct server *srv) {
  mutex_lock(&srv->workers_mutex);
  srv->active_workers += 1;
  mutex_unlock(&srv->workers_mutex);
}

static void worker_end(struct server *srv) {
  mutex_lock(&srv->workers_mutex);
  srv->active_workers -= 1;
  if (srv->active_workers == 0) {
    cond_broadcast(&srv->workers_cond);
  }
  mutex_unlock(&srv->workers_mutex);
}

static void server_wait_workers(struct server *srv) {
  mutex_lock(&srv->workers_mutex);
  while (srv->active_workers > 0) {
    cond_wait(&srv->workers_cond, &srv->workers_mutex);
  }
  mutex_unlock(&srv->workers_mutex);
}

struct unload_task {
  struct server *srv;
  uint32_t req_id;
  uint32_t lib_id;
};

static void run_unload_task(void *arg) {
  struct unload_task *t = (struct unload_task *)arg;
  struct server *srv = t->srv;
  uint32_t req_id = t->req_id;
  uint32_t lib_id = t->lib_id;
  sc_free(t);

  if (registry_unload(&srv->registry, lib_id)) {
    server_send_frame(srv, OP_UNLOADED, req_id, NULL, 0);
  } else {
    server_send_error_str(srv, req_id, ERR_INVALID_LIB_ID, "invalid or already unloaded lib_id");
  }
  worker_end(srv);
}

struct call_task {
  struct server *srv;
  uint32_t req_id;
  uint32_t func_id;
  uint8_t *input;
  size_t input_len;
};

static void run_call_task(void *arg) {
  struct call_task *t = (struct call_task *)arg;
  struct server *srv = t->srv;
  uint32_t req_id = t->req_id;
  uint32_t func_id = t->func_id;
  uint8_t *input = t->input;
  size_t input_len = t->input_len;
  sc_free(t);

  uint32_t lib_id = 0;
  moonbit_sidecar_fn_t fn = NULL;
  if (!registry_acquire_call(&srv->registry, func_id, &lib_id, &fn)) {
    sc_free_aligned16(input);
    server_send_error_str(srv, req_id, ERR_INVALID_FUNC_ID, "invalid or unloaded func_id");
    worker_end(srv);
    return;
  }

  struct moonbit_sidecar_ctx ctx;
  ctx.max_frame_size = srv->max_frame_size;
  ctx.closing_flag = &srv->closing;
  atomic_init(&ctx.cancelled, false);
  ctx.out_buf = (uint8_t *)sc_malloc(256u);
  ctx.out_len = HEADER_LEN;
  ctx.out_cap = ctx.out_buf ? 256u : 0;
  ctx.reserved_cap = 0;
  ctx.overflowed = false;

  if (!ctx.out_buf) {
    registry_release_call(&srv->registry, lib_id);
    sc_free_aligned16(input);
    server_send_error_str(srv, req_id, ERR_FRAME_TOO_LARGE, "out of memory preparing call");
    worker_end(srv);
    return;
  }

  fn(&g_sidecar_api, &ctx, input, input_len);

  registry_release_call(&srv->registry, lib_id);
  sc_free_aligned16(input);

  if (ctx.overflowed) {
    server_send_error_str(srv, req_id, ERR_FRAME_TOO_LARGE, "plugin output exceeded max_frame_size");
  } else {
    encode_header(ctx.out_buf, OP_CALLED, req_id, (uint32_t)(ctx.out_len - HEADER_LEN));
    server_send_raw(srv, ctx.out_buf, ctx.out_len);
  }

  sc_free(ctx.out_buf);
  worker_end(srv);
}

static int drain_payload(socket_handle_t sock, uint32_t len) {
  uint8_t scratch[512];
  while (len > 0) {
    size_t chunk = len > sizeof(scratch) ? sizeof(scratch) : (size_t)len;
    if (sock_read_all(sock, scratch, chunk) != 0) return -1;
    len -= (uint32_t)chunk;
  }
  return 0;
}

static int server_send_hello(struct server *srv, const uint8_t token[TOKEN_LEN]) {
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
  write_u32le(buf + pos, srv->max_frame_size);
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

  return server_send_frame(srv, OP_HELLO, 0, buf, (uint32_t)pos);
}

static int server_run(struct server *srv, const uint8_t token[TOKEN_LEN]) {
  if (server_send_hello(srv, token) != 0) return 1;

  for (;;) {
    uint8_t hdr[HEADER_LEN];
    if (sock_read_all(srv->sock, hdr, HEADER_LEN) != 0) break;

    uint8_t ver = hdr[0];
    uint8_t op = hdr[1];
    uint32_t req_id = read_u32le(hdr + 4);
    uint32_t length = read_u32le(hdr + 8);

    if (ver != PROTOCOL_VERSION) {
      server_send_error_str(srv, 0, ERR_INVALID_FRAME, "invalid protocol version or opcode");
      break;
    }

    if (length > srv->max_frame_size) {
      server_send_error_str(srv, req_id, ERR_FRAME_TOO_LARGE, "request frame exceeds max_frame_size");
      break;
    }

    switch (op) {
      case OP_LOAD: {
        if (length == 0) {
          server_send_error_str(srv, req_id, ERR_INVALID_FRAME, "LOAD path must not be empty");
          break;
        }
        char *path = (char *)sc_malloc(length);
        if (!path) {
          server_send_error_str(srv, req_id, ERR_FRAME_TOO_LARGE, "out of memory loading library");
          goto done;
        }
        if (sock_read_all(srv->sock, (uint8_t *)path, length) != 0) {
          sc_free(path);
          goto done;
        }
        uint32_t lib_id = 0;
        uint16_t err_code = ERR_LIB_LOAD_FAILED;
        char err_buf[512];
        if (registry_load(&srv->registry, path, length, &lib_id, err_buf, sizeof(err_buf), &err_code)) {
          uint8_t out[4];
          write_u32le(out, lib_id);
          if (server_send_frame(srv, OP_LOADED, req_id, out, 4) != 0) {
            sc_free(path);
            goto done;
          }
        } else {
          if (server_send_error_str(srv, req_id, err_code, err_buf) != 0) {
            sc_free(path);
            goto done;
          }
        }
        sc_free(path);
        break;
      }

      case OP_UNLOAD: {
        if (length != 4) {
          if (drain_payload(srv->sock, length) != 0) goto done;
          if (server_send_error_str(srv, req_id, ERR_INVALID_FRAME, "UNLOAD requires 4-byte lib_id") != 0) goto done;
          break;
        }
        uint8_t id_bytes[4];
        if (sock_read_all(srv->sock, id_bytes, 4) != 0) goto done;
        uint32_t lib_id = read_u32le(id_bytes);

        struct unload_task *task = (struct unload_task *)sc_malloc(sizeof(struct unload_task));
        if (!task) {
          server_send_error_str(srv, req_id, ERR_FRAME_TOO_LARGE, "out of memory unloading library");
          break;
        }
        task->srv = srv;
        task->req_id = req_id;
        task->lib_id = lib_id;
        worker_begin(srv);
        if (!spawn_detached_thread(run_unload_task, task)) {
          run_unload_task(task);
        }
        break;
      }

      case OP_FIND: {
        if (length < 5) {
          if (drain_payload(srv->sock, length) != 0) goto done;
          if (server_send_error_str(srv, req_id, ERR_INVALID_FRAME, "FIND requires lib_id and non-empty symbol") != 0)
            goto done;
          break;
        }
        uint8_t *payload = (uint8_t *)sc_malloc(length);
        if (!payload) {
          server_send_error_str(srv, req_id, ERR_FRAME_TOO_LARGE, "out of memory looking up symbol");
          goto done;
        }
        if (sock_read_all(srv->sock, payload, length) != 0) {
          sc_free(payload);
          goto done;
        }
        uint32_t lib_id = read_u32le(payload);
        const char *sym = (const char *)(payload + 4);
        size_t sym_len = length - 4;
        uint32_t func_id = 0;
        int rc = registry_find(&srv->registry, lib_id, sym, sym_len, &func_id);
        int send_rc = 0;
        if (rc == FIND_OK) {
          uint8_t out[4];
          write_u32le(out, func_id);
          send_rc = server_send_frame(srv, OP_FOUND, req_id, out, 4);
        } else if (rc == FIND_INVALID_LIB) {
          send_rc = server_send_error_str(srv, req_id, ERR_INVALID_LIB_ID, "invalid or unloaded lib_id");
        } else if (rc == FIND_SYMBOL_NOT_FOUND) {
          send_rc = server_send_error(srv, req_id, ERR_SYMBOL_NOT_FOUND, sym, sym_len);
        } else {
          send_rc = server_send_error_str(srv, req_id, ERR_FRAME_TOO_LARGE, "out of memory looking up symbol");
        }
        sc_free(payload);
        if (send_rc != 0) goto done;
        break;
      }

      case OP_CALL: {
        if (length < 4) {
          if (drain_payload(srv->sock, length) != 0) goto done;
          if (server_send_error_str(srv, req_id, ERR_INVALID_FRAME, "CALL requires 4-byte func_id") != 0) goto done;
          break;
        }
        uint8_t fid_bytes[4];
        if (sock_read_all(srv->sock, fid_bytes, 4) != 0) goto done;
        uint32_t func_id = read_u32le(fid_bytes);
        size_t input_len = length - 4;
        uint8_t *input = (uint8_t *)sc_alloc_aligned16(input_len);
        if (!input) {
          server_send_error_str(srv, req_id, ERR_FRAME_TOO_LARGE, "out of memory preparing call");
          goto done;
        }
        if (input_len > 0 && sock_read_all(srv->sock, input, input_len) != 0) {
          sc_free_aligned16(input);
          goto done;
        }
        struct call_task *task = (struct call_task *)sc_malloc(sizeof(struct call_task));
        if (!task) {
          sc_free_aligned16(input);
          server_send_error_str(srv, req_id, ERR_FRAME_TOO_LARGE, "out of memory preparing call");
          break;
        }
        task->srv = srv;
        task->req_id = req_id;
        task->func_id = func_id;
        task->input = input;
        task->input_len = input_len;
        worker_begin(srv);
        if (!spawn_detached_thread(run_call_task, task)) {
          run_call_task(task);
        }
        break;
      }

      case OP_CANCEL: {
        if (drain_payload(srv->sock, length) != 0) goto done;
        if (server_send_error_str(srv, req_id, ERR_UNSUPPORTED, "CANCEL is reserved in protocol v1") != 0) goto done;
        break;
      }

      default: {
        if (op != OP_HELLO && op != OP_LOADED && op != OP_UNLOADED && op != OP_FOUND &&
            op != OP_CALLED && op != OP_ERROR) {
          server_send_error_str(srv, 0, ERR_INVALID_FRAME, "invalid protocol version or opcode");
          goto done;
        }
        if (drain_payload(srv->sock, length) != 0) goto done;
        if (server_send_error_str(srv, req_id, ERR_INVALID_FRAME, "unexpected opcode from client") != 0) goto done;
        break;
      }
    }
  }

done:
  atomic_store_explicit(&srv->closing, true, memory_order_release);
  server_wait_workers(srv);
  registry_close_all(&srv->registry);
  return 0;
}

/* ========================================================================= */
/* CLI argument parsing & hex token decoding                                 */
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

static int run_server_main(int argc, char **argv, const char *env_token) {
  bool has_port = false;
  uint16_t port = 0;
  const char *token_hex = env_token;
  uint32_t max_frame_size = DEFAULT_MAX_FRAME_SIZE;

  for (int i = 1; i < argc; i++) {
    if (sc_streq(argv[i], "--port")) {
      uint32_t v = 0;
      if (i + 1 >= argc || !parse_u32(argv[++i], &v) || v > 65535u) return 1;
      port = (uint16_t)v;
      has_port = true;
    } else if (sc_streq(argv[i], "--token")) {
      if (i + 1 >= argc) return 1;
      token_hex = argv[++i];
    } else if (sc_streq(argv[i], "--max-frame-size")) {
      if (i + 1 >= argc || !parse_u32(argv[++i], &max_frame_size)) return 1;
    } else {
      return 1;
    }
  }

  uint8_t token[TOKEN_LEN];
  if (!has_port || !parse_hex_token(token_hex, token)) return 1;

  socket_handle_t sock = connect_loopback(port);
  if (sock == INVALID_SOCK) return 1;

  struct server srv;
  memset(&srv, 0, sizeof(srv));
  srv.sock = sock;
  srv.max_frame_size = max_frame_size;
  mutex_init(&srv.write_mutex);
  registry_init(&srv.registry);
  atomic_init(&srv.closing, false);
  mutex_init(&srv.workers_mutex);
  cond_init(&srv.workers_cond);
  srv.active_workers = 0;

  int rc = server_run(&srv, token);
  sock_close(sock);
  return rc;
}

/* ========================================================================= */
/* Entry points                                                              */
/* ========================================================================= */

#if defined(_WIN32)

static int parse_win_cmdline(char *cmd, char **argv, int max_args) {
  int argc = 0;
  char *p = cmd;
  while (*p && argc < max_args) {
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) break;
    if (*p == '"') {
      p++;
      argv[argc++] = p;
      while (*p && *p != '"') p++;
      if (*p == '"') *p++ = '\0';
    } else {
      argv[argc++] = p;
      while (*p && *p != ' ' && *p != '\t') p++;
      if (*p) *p++ = '\0';
    }
  }
  return argc;
}

static int sidecar_win_main(void) {
  g_heap = GetProcessHeap();
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;

  const char *raw_cmd = GetCommandLineA();
  char *cmd_copy = sc_strndup(raw_cmd, sc_strlen(raw_cmd));
  if (!cmd_copy) {
    WSACleanup();
    return 1;
  }
  char *argv[32];
  int argc = parse_win_cmdline(cmd_copy, argv, 32);

  char env_buf[128];
  DWORD env_n = GetEnvironmentVariableA("SIDECAR_TOKEN", env_buf, (DWORD)sizeof(env_buf));
  const char *env_token = (env_n > 0 && env_n < sizeof(env_buf)) ? env_buf : NULL;

  int rc = run_server_main(argc, argv, env_token);
  sc_free(cmd_copy);
  WSACleanup();
  return rc;
}

void mainCRTStartup(void) {
  ExitProcess((UINT)sidecar_win_main());
}

#else

int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);
  return run_server_main(argc, argv, getenv("SIDECAR_TOKEN"));
}

#endif
