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

#ifndef HDR_TEST
extern int close_nocancel(int) __asm__("_close$NOCANCEL");
extern ssize_t write_nocancel(int, const void *, size_t) __asm__("_write$NOCANCEL");
extern ssize_t writev_nocancel(int, const struct iovec *, int) __asm__("_writev$NOCANCEL");
#endif
typedef ssize_t (*write_fn)(int, const void *, size_t);
typedef ssize_t (*writev_fn)(int, const struct iovec *, int);

// Protects the parser registry and the single waiting clipboard item. Never
// wait for a terminal or perform terminal I/O while holding this lock.
static os_unfair_lock mu = OS_UNFAIR_LOCK_INIT;
static _Atomic pid_t owner;
// Per-thread reentry flag. A pthread key, unlike _Thread_local storage, is
// never allocated lazily on first access, so a signal handler can read it.
// Valid only once owner is set.
static pthread_key_t inside_key;

static bool inside(void) { return pthread_getspecific(inside_key) != NULL; }
static void set_inside(bool on) { pthread_setspecific(inside_key, on ? (void *)1 : NULL); }
static dispatch_queue_t pbq;
static CFDataRef pending;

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
  os_unfair_lock_lock(&mu);
  CFDataRef data = pending;
  pending = NULL;
  os_unfair_lock_unlock(&mu);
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
  os_unfair_lock_lock(&mu);
  if (owner && !pbq) pbq = dispatch_queue_create("hdr", NULL);
  if (owner && pbq) {
    CFDataRef old = pending;
    pending = data;
    data = old;
    if (!old) dispatch_async_f(pbq, NULL, copy_one);
  }
  os_unfair_lock_unlock(&mu);
  if (data) CFRelease(data);
}

// Only incomplete sequences need state across calls. Descriptor numbers
// can be reused, and several descriptors can write to the same terminal.
typedef struct Parser {
  struct Parser *next;
  dev_t device;
  pthread_mutex_t io;
  unsigned users;
  _Atomic int fd;
  size_t matched, sent;
  bool osc, escaped, overflow;
  u8 *body;
  size_t len, cap;
} Parser;

static Parser *parsers;
static _Atomic bool active;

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
  if (!n) return 0;
  const u8 *end = b + n, *cursor = b;
  while (cursor < end) {
    const u8 *esc = memchr(cursor, 27, (size_t)(end - cursor));
    if (!esc) break;
    size_t rest = (size_t)(end - esc);
    if (rest < HLEN) {
      if (!memcmp(esc, header, rest)) return (size_t)(esc - b);
      cursor = esc + 1;
      continue;
    }
    if (!memcmp(esc + 1, "]52;", 4)) return (size_t)(esc - b);
    // A redraw can contain thousands of color changes and OSC 8 links.
    // Every other possible header needs a '5' at least three bytes on.
    const u8 *five = memchr(esc + 3, '5', rest - 3);
    if (!five) {
      if (end[-1] == 27) return n - 1;
      if (end[-2] == 27 && end[-1] == ']') return n - 2;
      break;
    }
    if (five[-2] == 27 && five[-1] == ']') {
      size_t left = (size_t)(end - five);
      if (left == 1 || (five[1] == '2' && (left == 2 || five[2] == ';')))
        return (size_t)(five - b) - 2;
    }
    cursor = five + 1;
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
static ssize_t feed(Parser *p, int fd, const u8 *b, size_t n, write_fn emit) {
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
      ssize_t w = emit(fd, header + p->sent, p->matched - p->sent);
      if (w <= 0) return i ? (ssize_t)i : w;
      p->sent += (size_t)w;
      if (p->sent == p->matched) p->matched = p->sent = 0;
      continue;
    }
    size_t k = plain(b + i, n - i);
    if (k) {
      ssize_t w = emit(fd, b + i, k);
      if (w <= 0) return i ? (ssize_t)i : w;
      i += (size_t)w;
      if ((size_t)w < k) break;
    }
    if (i < n) { p->matched = 1; i++; }
  }
  return (ssize_t)i;
}

static void free_parser(Parser *p) {
  pthread_mutex_destroy(&p->io);
  free(p->body);
  free(p);
}

// Writes look up the terminal (fd = -1); descriptor changes look up the
// last writer. Count waiters too, so io can be taken outside the registry.
static Parser *acquire_parser(dev_t device, int fd, bool create) {
  os_unfair_lock_lock(&mu);
  Parser *p = NULL;
  if (owner) {
    for (p = parsers; p; p = p->next)
      if (fd < 0 ? p->device == device : p->fd == fd) break;
    if (!p && create) {
      p = calloc(1, sizeof *p);
      if (p && pthread_mutex_init(&p->io, NULL)) { free(p); p = NULL; }
      if (p) {
        p->device = device;
        p->fd = -1;
        p->next = parsers;
        parsers = p;
        active = true;
      }
    }
    if (p) p->users++;
  }
  os_unfair_lock_unlock(&mu);
  if (p) pthread_mutex_lock(&p->io);
  return p;
}

// Also runs if the original write is a deferred pthread cancellation point.
static void release_parser(void *ctx) {
  Parser *p = ctx;
  os_unfair_lock_lock(&mu);
  bool retire = !--p->users && (!owner || (!p->matched && !p->osc));
  if (retire) {
    Parser **slot = &parsers;
    while (*slot != p) slot = &(*slot)->next;
    *slot = p->next;
    active = parsers != NULL;
  }
  pthread_mutex_unlock(&p->io);
  os_unfair_lock_unlock(&mu);
  if (retire) free_parser(p);
}

// Keep the cleanup scope (a setjmp boundary on glibc) local to the writes.
static ssize_t feedv(Parser *p, int fd, const struct iovec *v, int count, write_fn emit) {
  int error;
  ssize_t done;
  pthread_cleanup_push(release_parser, p);
  done = 0;
  p->fd = fd;
  for (int i = 0; i < count; i++) {
    ssize_t r = feed(p, fd, v[i].iov_base, v[i].iov_len, emit);
    if (r < 0) { if (!done) done = -1; break; }
    done += r;
    if ((size_t)r < v[i].iov_len) break;
  }
  error = errno;
  pthread_cleanup_pop(1);
  if (done < 0) errno = error;
  return done;
}

// Filtered spans must use the caller's matching write or write$NOCANCEL.
static ssize_t filter(int fd, const struct iovec *v, int count, write_fn one, writev_fn many) {
  int saved = errno;
  if (owner != getpid() || inside() || fd < 0 || !v || count <= 0 || count > IOV_MAX)
    goto direct;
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
    if (n > max_write - total || (n && !v[i].iov_base)) goto direct;
    total += n;
  }
  // Plain output with no pending sequence costs no extra system call.
  bool candidate = false;
  for (int i = 0; i < count && !candidate; i++)
    candidate = plain(v[i].iov_base, v[i].iov_len) < v[i].iov_len;
  if (!total || (!candidate && !active)) goto direct;
  set_inside(true);
  // Never filter file, socket or pipe payloads. Do not cache fd numbers.
  dev_t device;
  if (!character_device(fd, &device) || !terminal(fd, &device)) goto bypass;
  // isatty also accepts an input-only descriptor. Never report a successful
  // write or change the clipboard when the kernel would reject the write.
  int flags = fcntl(fd, F_GETFL);
  if (flags == -1 || (flags & O_ACCMODE) == O_RDONLY) goto bypass;

  Parser *p = acquire_parser(device, -1, candidate);
  if (!p) goto bypass;
  ssize_t done = feedv(p, fd, v, count, one);
  int error = errno;
  set_inside(false);
  errno = done < 0 ? error : saved;
  return done;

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
  return filter(fd, v, count, write, writev);
}

// Flush only literal bytes already accepted, never an unfinished OSC body.
// Check the pinned device in case an unhooked operation reused the number.
static void flush_held(Parser *p, int fd) {
  dev_t device;
  if (!character_device(fd, &device) || !terminal(fd, &device) || device != p->device)
    return;
  while (p->sent < p->matched) {
    ssize_t n = write_nocancel(fd, header + p->sent, p->matched - p->sent);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    p->sent += (size_t)n;
  }
}

typedef struct { Parser *parser; int pin; } Replacement;

static void release_replacement(void *ctx) {
  Replacement *change = ctx;
  if (change->pin >= 0) close_nocancel(change->pin);
  release_parser(change->parser);
}

// Pin the old description, but commit its prefix only if close/dup2 succeeds.
// A failed dup2 must leave a split OSC 52 intact for the next write.
static int replace_fd(int fd, int source, int (*close_fn)(int)) {
  int saved = errno;
  if (fd < 0 || owner != getpid() || !active || inside()) goto direct;
  set_inside(true);
  Parser *p = acquire_parser(0, fd, false);
  if (!p) {
    set_inside(false);
    goto direct;
  }
  Replacement change = {p, -1};
  int result, error;
  pthread_cleanup_push(release_replacement, &change);
  if (p->fd == fd && p->matched) change.pin = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  errno = saved;
  if (!close_fn && change.pin >= 0 && change.pin == source) {
    // The temporary duplicate occupied a previously invalid source number.
    result = -1;
    errno = EBADF;
  } else {
    result = close_fn ? close_fn(fd) : dup2(source, fd);
  }
  error = errno;
  if (result >= 0 && p->fd == fd) {
    if (change.pin >= 0) flush_held(p, change.pin);
    p->matched = p->sent = 0;
    end_osc(p, false);
    p->fd = -1;
  }
  pthread_cleanup_pop(1);
  set_inside(false);
  errno = error;
  return result;

direct:
  errno = saved;
  return close_fn ? close_fn(fd) : dup2(source, fd);
}

int hdr_close(int fd) {
  return replace_fd(fd, -1, close);
}

int hdr_dup2(int a, int b) {
  if (a < 0 || b < 0) { errno = EBADF; return -1; }
  return a == b ? dup2(a, b) : replace_fd(b, a, NULL);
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
  // A writer on a full terminal must not prevent process exit. Busy
  // parsers retire themselves when their last user releases them.
  Parser *idle = NULL;
  for (Parser **slot = &parsers; *slot; ) {
    Parser *p = *slot;
    if (p->users) { slot = &p->next; continue; }
    *slot = p->next;
    p->next = idle;
    idle = p;
  }
  active = parsers != NULL;
  os_unfair_lock_unlock(&mu);
  while (idle) {
    Parser *p = idle;
    idle = p->next;
    if (p->matched) {
      int pin = fcntl(p->fd, F_DUPFD_CLOEXEC, 0);
      if (pin >= 0) { flush_held(p, pin); close_nocancel(pin); }
    }
    free_parser(p);
  }
  if (pbq) dispatch_sync_f(pbq, NULL, barrier);
  set_inside(false);
}

// Code built with __DARWIN_NON_CANCELABLE, or calling these directly, skips
// the plain write/writev/close symbols.
ssize_t hdr_write_nc(int fd, const void *b, size_t n) {
  struct iovec v = {(void *)b, n};
  return filter(fd, &v, 1, write_nocancel, NULL);
}

ssize_t hdr_writev_nc(int fd, const struct iovec *v, int count) {
  return filter(fd, v, count, write_nocancel, writev_nocancel);
}

int hdr_close_nc(int fd) {
  return replace_fd(fd, -1, close_nocancel);
}

#ifndef HDR_TEST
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
