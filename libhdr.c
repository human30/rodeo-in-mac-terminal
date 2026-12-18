#ifndef HDR_TEST
#include <ApplicationServices/ApplicationServices.h>
#include <dispatch/dispatch.h>
#include <os/lock.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

typedef unsigned char u8;
static const u8 header[] = "\033]52;";
enum { HLEN = sizeof header - 1, LIMIT = 1 << 22 };

static os_unfair_lock mu = OS_UNFAIR_LOCK_INIT;
static _Atomic pid_t owner;
// Per-thread reentry flag. A pthread key, unlike _Thread_local storage, is
// never allocated lazily on first access, so a signal handler can read it.
// Valid only once owner is set.
static pthread_key_t inside_key;

static bool inside(void) { return pthread_getspecific(inside_key) != NULL; }
static void set_inside(bool on) { pthread_setspecific(inside_key, on ? (void *)1 : NULL); }
static dispatch_queue_t pbq;
static _Atomic(CFDataRef) pending;

#ifndef HDR_TEST
static void paste(CFDataRef data) {
  static PasteboardRef pb;
  for (int attempt = 0; attempt < 2; attempt++) {
    if (!pb && PasteboardCreate(kPasteboardClipboard, &pb) != noErr) {
      pb = NULL;
      continue;
    }
    PasteboardSynchronize(pb);
    if (PasteboardClear(pb) == noErr &&
        PasteboardPutItemFlavor(pb, (PasteboardItemID)1,
                                CFSTR("public.utf8-plain-text"), data, 0) == noErr)
      return;
    CFRelease(pb);
    pb = NULL;
  }
}
#endif

// Only the transition from empty to full schedules a job. While the worker
// owns one item, subsequent copies can replace the single waiting item.
static void copy_one(void *ctx) {
  (void)ctx;
  CFDataRef data = atomic_exchange(&pending, NULL);
  paste(data);
  CFRelease(data);
}

static int base64(u8 c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  return c == '+' ? 62 : c == '/' ? 63 : -1;
}

static void osc_done(u8 *body, size_t len) {
  u8 *sep = len ? memchr(body, ';', len) : NULL;
  if (!sep) return;
  u8 *out = sep + 1, *q = out;
  unsigned acc = 0, bits = 0, pad = 0;
  for (u8 *p = out; p < body + len; p++) {
    if (*p == ' ' || (*p >= '\t' && *p <= '\r')) continue;
    if (*p == '=') { pad++; continue; }
    int v = base64(*p);
    if (pad || v < 0) return;
    acc = (acc << 6) | (unsigned)v;
    bits += 6;
    if (bits >= 8) { bits -= 8; *q++ = (u8)(acc >> bits); }
  }
  if (q == out || bits == 6 || (pad && pad != bits / 2)) return;

  CFDataRef data = CFDataCreate(NULL, out, (CFIndex)(q - out));
  if (!data) return;
  if (!pbq) pbq = dispatch_queue_create("hdr", NULL);
  CFDataRef old = atomic_exchange(&pending, data);
  if (old) CFRelease(old);
  else dispatch_async_f(pbq, NULL, copy_one);
}

// Only incomplete sequences need state across calls. Descriptor numbers
// can be reused, and several descriptors can write to the same terminal.
typedef struct Parser {
  struct Parser *next;
  dev_t device;
  int fd;
  uint64_t generation;
  size_t matched, sent;
  bool osc, escaped, overflow;
  u8 *body;
  size_t len, cap;
} Parser;

static Parser *parsers;
static _Atomic bool active;
static _Atomic uint64_t generation;

#ifdef __APPLE__
static dev_t tty_alias = (dev_t)-1;
#endif

static bool character_device(int fd, dev_t *device) {
  struct stat st;
  if (fstat(fd, &st) || !S_ISCHR(st.st_mode)) return false;
  *device = st.st_rdev;
  return true;
}

static bool terminal(int fd, dev_t *device) {
  if (!isatty(fd)) return false;
#ifdef __APPLE__
  char name[128];
  if (ioctl(fd, TIOCPTYGNAME, name) == 0) return false; // master writes are input
  if (*device == tty_alias) {
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc info;
    size_t len = sizeof info;
    if (!sysctl(mib, 4, &info, &len, NULL, 0) && len == sizeof info)
      *device = info.kp_eproc.e_tdev;
  }
#else
  unsigned number;
  if (ioctl(fd, TIOCGPTN, &number) == 0) return false;
  if (ioctl(fd, TIOCGDEV, &number) == 0) *device = number;
#endif
  return true;
}

// Return the length of the contiguous pass-through span, including OSC 0/8
// and other escapes. Only a complete header or its trailing prefix can stop it.
static size_t plain(const u8 *b, size_t n) {
  for (size_t i = 0; i < n; ) {
    const u8 *esc = memchr(b + i, 27, n - i);
    if (!esc) break;
    i = (size_t)(esc - b);
    if (!memcmp(esc, header, n - i < HLEN ? n - i : HLEN)) return i;
    i++;
  }
  return n;
}

static void append(Parser *p, const u8 *b, size_t n) {
  if (p->overflow || !n) return;
  if (n > LIMIT - p->len) { p->overflow = true; return; }
  size_t need = p->len + n;
  if (need > p->cap) {
    size_t cap = need > LIMIT / 2 ? LIMIT : need * 2;
    u8 *body = realloc(p->body, cap);
    if (!body) { p->overflow = true; return; }
    p->body = body;
    p->cap = cap;
  }
  memcpy(p->body + p->len, b, n);
  p->len = need;
}

static void end_osc(Parser *p, bool commit) {
  if (commit && !p->overflow) osc_done(p->body, p->len);
  p->osc = p->escaped = p->overflow = false;
  p->len = 0;
}

// Commit input in order. A short write never consumes the rest of the span
// or runs a later clipboard operation. Prefix bytes accepted in a previous
// call belong to that call even if they now have to be written literally.
static ssize_t feed(Parser *p, int fd, const u8 *b, size_t n) {
  size_t i = 0;
  while (i < n) {
    if (p->escaped) {
      if (b[i] == '\\') { end_osc(p, true); i++; continue; }
      // A new escape cancels the unterminated body. Reparse the held ESC.
      end_osc(p, false);
      p->matched = 1;
    }
    if (p->osc) {
      // Stop at the first control byte in one pass. Searching the entire
      // remaining buffer for BEL on each ST-terminated OSC was quadratic.
      size_t start = i;
      while (i < n && b[i] != 7 && b[i] != 27 && b[i] != 24 && b[i] != 26) i++;
      append(p, b + start, i - start);
      if (i < n) {
        if (b[i] == 27) p->escaped = true;
        else end_osc(p, b[i] == 7); // BEL commits, CAN and SUB cancel
        i++;
      }
      continue;
    }
    if (p->matched) {
      if (!p->sent && b[i] == header[p->matched]) {
        i++;
        if (++p->matched == HLEN) { p->matched = 0; p->osc = true; }
        continue;
      }
      ssize_t w = write(fd, header + p->sent, p->matched - p->sent);
      if (w <= 0) return i ? (ssize_t)i : w;
      p->sent += (size_t)w;
      if (p->sent == p->matched) p->matched = p->sent = 0;
      continue;
    }
    size_t k = plain(b + i, n - i);
    if (k) {
      ssize_t w = write(fd, b + i, k);
      if (w <= 0) return i ? (ssize_t)i : w;
      i += (size_t)w;
      if ((size_t)w < k) break;
    }
    if (i < n) { p->matched = 1; i++; }
  }
  return (ssize_t)i;
}

static void remove_parser(Parser **slot) {
  Parser *p = *slot;
  *slot = p->next;
  free(p->body);
  free(p);
  active = parsers != NULL;
}

// Write the literal prefix bytes a parser still holds, if its last descriptor
// reaches the same terminal. Pin the description first: an unhooked dup2 or
// close may have pointed the number elsewhere.
static void release_held(Parser *p) {
  int fd = fcntl(p->fd, F_DUPFD_CLOEXEC, 0);
  if (fd < 0) return;
  dev_t device;
  if (character_device(fd, &device) && terminal(fd, &device) && device == p->device)
    (void)write(fd, header + p->sent, p->matched - p->sent);
  close(fd);
}

typedef ssize_t (*write_fn)(int, const void *, size_t);
typedef ssize_t (*writev_fn)(int, const struct iovec *, int);

// Exactly one of one/many is set: the call to make when the data passes through.
static ssize_t filter(int fd, const struct iovec *v, int count, write_fn one, writev_fn many) {
  int saved = errno;
  if (owner != getpid() || inside() || fd < 0 || !v || count <= 0 || count > IOV_MAX)
    goto direct;
  set_inside(true);
  // Validate the whole vector before touching payloads. Darwin rejects
  // aggregate lengths above INT_MAX before copying any bytes.
#ifdef __APPLE__
  const size_t max_write = INT_MAX;
#else
  const size_t max_write = SSIZE_MAX;
#endif
  size_t total = 0;
  for (int i = 0; i < count; i++) {
    size_t n = v[i].iov_len;
    if (n > max_write - total || (n && !v[i].iov_base)) goto bypass;
    total += n;
  }
  // Plain output with no pending sequence costs no extra system call.
  bool candidate = false;
  for (int i = 0; i < count && !candidate; i++)
    candidate = plain(v[i].iov_base, v[i].iov_len) < v[i].iov_len;
  if (!total || (!candidate && !active)) goto bypass;
  // Never filter file, socket or pipe payloads. Do not cache fd numbers.
  dev_t device;
  if (!character_device(fd, &device) || !terminal(fd, &device)) goto bypass;
  // isatty also accepts an input-only descriptor. Never report a successful
  // write or change the clipboard when the kernel would reject the write.
  int flags = fcntl(fd, F_GETFL);
  if (flags == -1 || (flags & O_ACCMODE) == O_RDONLY) goto bypass;

  os_unfair_lock_lock(&mu);
  if (!owner) goto unlock;
  Parser **slot = &parsers;
  while (*slot && (*slot)->device != device) slot = &(*slot)->next;
  if (!*slot) {
    if (!candidate) goto unlock;
    *slot = calloc(1, sizeof **slot);
    if (!*slot) goto unlock;
    (*slot)->device = device;
    active = true;
  }
  Parser *p = *slot;
  p->fd = fd;
  p->generation = ++generation;
  ssize_t done = 0;
  for (int i = 0; i < count; i++) {
    ssize_t r = feed(p, fd, v[i].iov_base, v[i].iov_len);
    if (r < 0) { if (!done) done = -1; break; }
    done += r;
    if ((size_t)r < v[i].iov_len) break;
  }
  int error = errno;
  if (!p->matched && !p->osc) remove_parser(slot);
  os_unfair_lock_unlock(&mu);
  set_inside(false);
  errno = done < 0 ? error : saved;
  return done;

unlock:
  os_unfair_lock_unlock(&mu);
bypass:
  set_inside(false);
direct:
  errno = saved;
  return many ? many(fd, v, count) : one(fd, v->iov_base, v->iov_len);
}

ssize_t hdr_write(int fd, const void *b, size_t n) {
  struct iovec v = {(void *)b, n};
  return filter(fd, &v, 1, write, NULL);
}

ssize_t hdr_writev(int fd, const struct iovec *v, int count) {
  return filter(fd, v, count, NULL, writev);
}

// Before fd is closed, write the prefix bytes that it already reported as
// written; nothing could continue them through this descriptor afterwards.
static void settle(int fd) {
  if (owner != getpid() || !active || inside()) return;
  set_inside(true);
  int saved = errno;
  os_unfair_lock_lock(&mu);
  for (Parser **slot = &parsers; *slot; ) {
    Parser *p = *slot;
    if (p->fd == fd && p->matched && !p->osc) {
      release_held(p);
      remove_parser(slot);
    } else {
      slot = &p->next;
    }
  }
  os_unfair_lock_unlock(&mu);
  errno = saved;
  set_inside(false);
}

// A different thread may already have reused fd by the time close returns.
static void forget(int fd, uint64_t before) {
  if (owner != getpid() || !active || inside()) return;
  set_inside(true);
  int saved = errno;
  os_unfair_lock_lock(&mu);
  Parser **slot = &parsers;
  while (*slot) {
    if ((*slot)->fd == fd && (*slot)->generation <= before) remove_parser(slot);
    else slot = &(*slot)->next;
  }
  os_unfair_lock_unlock(&mu);
  errno = saved;
  set_inside(false);
}

int hdr_close(int fd) {
  settle(fd);
  uint64_t before = generation;
  int r = close(fd);
  if (!r) forget(fd, before);
  return r;
}

int hdr_dup2(int a, int b) {
  if (a != b) settle(b);
  uint64_t before = generation;
  int r = dup2(a, b);
  if (r >= 0 && a != b) forget(b, before);
  return r;
}

__attribute__((constructor)) static void hdr_init(void) {
#ifdef __APPLE__
  struct stat st;
  if (!stat("/dev/tty", &st)) tty_alias = st.st_rdev;
#endif
  if (!pthread_key_create(&inside_key, NULL)) owner = getpid();
}

static void barrier(void *ctx) { (void)ctx; }

__attribute__((destructor)) static void hdr_fini(void) {
  if (owner != getpid() || inside()) return;
  set_inside(true);
  os_unfair_lock_lock(&mu);
  owner = 0;
  while (parsers) {
    Parser *p = parsers;
    if (p->matched) release_held(p);
    remove_parser(&parsers);
  }
  os_unfair_lock_unlock(&mu);
  if (pbq) dispatch_sync_f(pbq, NULL, barrier);
  set_inside(false);
}

#ifndef HDR_TEST
extern int close_nocancel(int) __asm__("_close$NOCANCEL");
extern ssize_t write_nocancel(int, const void *, size_t) __asm__("_write$NOCANCEL");
extern ssize_t writev_nocancel(int, const struct iovec *, int) __asm__("_writev$NOCANCEL");

// Code built with __DARWIN_NON_CANCELABLE, or calling these directly, skips
// the plain write/writev/close symbols.
ssize_t hdr_write_nc(int fd, const void *b, size_t n) {
  struct iovec v = {(void *)b, n};
  return filter(fd, &v, 1, write_nocancel, NULL);
}

ssize_t hdr_writev_nc(int fd, const struct iovec *v, int count) {
  return filter(fd, v, count, NULL, writev_nocancel);
}

int hdr_close_nc(int fd) {
  settle(fd);
  uint64_t before = generation;
  int r = close_nocancel(fd);
  if (!r) forget(fd, before);
  return r;
}

#define IP(h, o) __attribute__((used, section("__DATA,__interpose"))) \
  static const void *_i_##h[2] = {(void *)(uintptr_t)h, (void *)(uintptr_t)o};
IP(hdr_write, write)
IP(hdr_writev, writev)
IP(hdr_close, close)
IP(hdr_dup2, dup2)
IP(hdr_close_nc, close_nocancel)
IP(hdr_write_nc, write_nocancel)
IP(hdr_writev_nc, writev_nocancel)
#endif
