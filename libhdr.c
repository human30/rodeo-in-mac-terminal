#ifndef HDR_TEST
#include <ApplicationServices/ApplicationServices.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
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
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(HDR_SCALAR)
#include <arm_neon.h>
#define HDR_NEON 1
#endif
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
typedef struct {
  size_t size;
  u8 *heap;
  u8 small[48];
} ClipboardItem;
static ClipboardItem pending;

// The launcher only needs libSystem. Load the public clipboard frameworks
// once on the first accepted copy, never for ordinary output or queries.
#ifndef HDR_TEST
static struct {
  __typeof__(&CFDataCreate) copy;
  __typeof__(&CFDataCreateWithBytesNoCopy) adopt;
  __typeof__(&CFRelease) release;
  __typeof__(&PasteboardCreate) create;
  __typeof__(&PasteboardSynchronize) sync;
  __typeof__(&PasteboardClear) clear;
  __typeof__(&PasteboardPutItemFlavor) put;
  CFAllocatorRef allocator;
  CFStringRef name, text;
  bool ready;
} api;

static void load_clipboard(void *ctx) {
  (void)ctx;
  void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",
                    RTLD_LAZY | RTLD_LOCAL);
  void *app = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices",
                     RTLD_LAZY | RTLD_LOCAL);
  if (!cf || !app) return;
  api.copy = dlsym(cf, "CFDataCreate");
  api.adopt = dlsym(cf, "CFDataCreateWithBytesNoCopy");
  api.release = dlsym(cf, "CFRelease");
  api.create = dlsym(app, "PasteboardCreate");
  api.sync = dlsym(app, "PasteboardSynchronize");
  api.clear = dlsym(app, "PasteboardClear");
  api.put = dlsym(app, "PasteboardPutItemFlavor");
  __typeof__(&CFStringCreateWithCString) string = dlsym(cf, "CFStringCreateWithCString");
  const CFAllocatorRef *allocator = dlsym(cf, "kCFAllocatorMalloc");
  if (!api.copy || !api.release || !api.create || !api.sync || !api.clear || !api.put || !string)
    return;
  if (allocator) api.allocator = *allocator;
#ifdef HDR_PRIVATE_BOARD
  api.name = kPasteboardUniqueName;
#else
  // kPasteboardClipboard is a CFSTR literal, which would force an eager link.
  api.name = string(NULL, "com.apple.pasteboard.clipboard", kCFStringEncodingASCII);
  if (!api.name) return;
#endif
  api.text = string(NULL, "public.utf8-plain-text", kCFStringEncodingASCII);
  api.ready = api.text != NULL;
}

static PasteboardRef board;
static void paste(CFDataRef data) {
  for (int attempt = 0; attempt < 2; attempt++) {
    if (!board && api.create(api.name, &board) != noErr) {
      board = NULL;
      continue;
    }
    api.sync(board);
    if (api.clear(board) == noErr &&
        api.put(board, (PasteboardItemID)1, api.text, data, 0) == noErr)
      return;
    api.release(board);
    board = NULL;
  }
}
#else
static const struct {
  __typeof__(&CFDataCreate) copy;
  __typeof__(&CFDataCreateWithBytesNoCopy) adopt;
  __typeof__(&CFRelease) release;
  void *allocator;
} api = { CFDataCreate, CFDataCreateWithBytesNoCopy, CFRelease, kCFAllocatorMalloc };
#endif

// Only the transition from empty to full schedules a job. While the worker
// owns one item, subsequent copies can replace the single waiting item.
static void copy_one(void *ctx) {
  (void)ctx;
  bool nested = inside();
  set_inside(true);
  os_unfair_lock_lock(&mu);
  ClipboardItem item = pending;
  pending = (ClipboardItem){0};
  os_unfair_lock_unlock(&mu);

  // Framework initialization and CFData creation belong to the worker.
  // Items replaced while pending never need either operation.
#ifndef HDR_TEST
  static dispatch_once_t once;
  dispatch_once_f(&once, NULL, load_clipboard);
  if (!api.ready) {
    free(item.heap);
    set_inside(nested);
    return;
  }
#endif
  CFDataRef data;
  if (item.heap && api.adopt && api.allocator) {
    data = api.adopt(NULL, item.heap, (CFIndex)item.size, api.allocator);
    if (data) item.heap = NULL;
  } else {
    data = api.copy(NULL, item.heap ? item.heap : item.small, (CFIndex)item.size);
  }
  free(item.heap);
  if (data) {
    paste(data);
    api.release(data);
  }
  set_inside(nested);
}

// Values are one-based so zero can mark every non-alphabet byte.
static const u8 sextet[256] = {
  ['+'] = 63, ['/'] = 64, ['0'] = 53,54,55,56,57,58,59,60,61,62,
  ['A'] = 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,
  ['a'] = 27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,52
};

typedef struct {
  size_t seen, used, cap;
  unsigned acc, bits, pad;
  bool value, invalid;
  u8 *heap;
  u8 small[sizeof pending.small];
} Decoder;

static void discard(Decoder *d) {
  free(d->heap);
  d->heap = NULL;
  d->invalid = true;
}

// Only decoded bytes survive across writes. Keep short strings inline, and
// give the final buffer directly to CFData for larger clipboard items.
static u8 *reserve(Decoder *d, size_t need) {
  if (!d->heap && need <= sizeof d->small) return d->small;
  if (need > d->cap) {
    size_t cap = d->cap * 2;
    if (cap < need) cap = need;
    if (cap > LIMIT / 4 * 3) cap = LIMIT / 4 * 3;
    bool was_inline = !d->heap;
    u8 *mem = realloc(d->heap, cap);
    if (!mem) return NULL;
    if (was_inline) memcpy(mem, d->small, d->used);
    d->heap = mem;
    d->cap = cap;
  }
  return d->heap;
}

static bool whitespace(u8 c) {
  return c == ' ' || (c >= '\t' && c <= '\r');
}

#ifdef HDR_NEON
static inline uint64_t neon_mask(uint8x16_t pred) {
  return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(pred), 4)), 0);
}

// Deinterleave sixteen Base64 quanta at a time. When whitespace or padding
// appears inside a block, commit the valid leading quanta and skip quantum-
// aligned whitespace while keeping the lookup tables resident in registers.
static size_t decode_blocks(const u8 *src, size_t n, u8 **dst_p) {
  const uint8x16x4_t low = vld1q_u8_x4(sextet);
  const uint8x16x4_t high = vld1q_u8_x4(sextet + 64);
  const uint8x16_t v64 = vdupq_n_u8(64);
  const uint8x16_t v63 = vdupq_n_u8(63);
  const uint8x16_t v1 = vdupq_n_u8(1);
  u8 *dst = *dst_p;
  size_t i = 0;
  while (n - i >= 64) {
    uint8x16x4_t v = vld4q_u8(src + i);
    uint8x16_t check = vdupq_n_u8(0);
    for (int j = 0; j < 4; j++) {
      uint8x16_t x = v.val[j];
      uint8x16_t value = vqtbx4q_u8(vqtbl4q_u8(low, x), high, vsubq_u8(x, v64));
      v.val[j] = vsubq_u8(value, v1);
      check = vorrq_u8(check, v.val[j]);
    }
    uint8x16x3_t bytes = {{
      vorrq_u8(vshlq_n_u8(v.val[0], 2), vshrq_n_u8(v.val[1], 4)),
      vorrq_u8(vshlq_n_u8(v.val[1], 4), vshrq_n_u8(v.val[2], 2)),
      vorrq_u8(vshlq_n_u8(v.val[2], 6), v.val[3])
    }};
    // Caller reserves at least 48 writable bytes at dst whenever n - i >= 64.
    vst3q_u8(dst, bytes);
    uint64_t bad = neon_mask(vcgtq_u8(check, v63));
    if (__builtin_expect(!bad, 1)) {
      dst += 48;
      i += 64;
      continue;
    }
    size_t good = (size_t)(__builtin_ctzll(bad) >> 2);
    dst += good * 3;
    i += good * 4;
    if (!whitespace(src[i])) break;
    do { i++; } while (i < n && whitespace(src[i]));
  }
  *dst_p = dst;
  return i;
}
#endif

static void decode(Decoder *d, const u8 *src, size_t n) {
  if (!n || d->invalid) return;
  if (n > LIMIT - d->seen) { discard(d); return; }
  d->seen += n;
  const u8 *end = src + n;
  if (!d->value) {
    const u8 *sep = memchr(src, ';', n);
    if (!sep) return;
    d->value = true;
    src = sep + 1;
  }
  while (src < end && whitespace(*src)) src++;
  if (src == end) return;
  if (d->pad || *src == '=') {
    // Only padding and whitespace may follow; no more bytes can be emitted.
    for (; src < end; src++) {
      if (whitespace(*src)) continue;
      if (*src == '=' && ++d->pad <= 2) continue;
      discard(d);
      return;
    }
    return;
  }
  if (!sextet[*src]) { discard(d); return; }
  // At most three output bytes per four input bytes, including carry.
  size_t need = d->used + (d->bits + 6 * (size_t)(end - src)) / 8;
  u8 *out = reserve(d, need);
  if (!out) { discard(d); return; }
  u8 *q = out + d->used;
  while (src < end) {
    if (!d->bits && !d->pad) {
#ifdef HDR_NEON
      if (end - src >= 64) src += decode_blocks(src, (size_t)(end - src), &q);
#endif
      while (end - src >= 4) {
        unsigned a = sextet[src[0]] - 1u, b = sextet[src[1]] - 1u;
        unsigned c = sextet[src[2]] - 1u, e = sextet[src[3]] - 1u;
        if ((a | b | c | e) > 63) break;
        *q++ = (u8)(a << 2 | b >> 4);
        *q++ = (u8)(b << 4 | c >> 2);
        *q++ = (u8)(c << 6 | e);
        src += 4;
      }
      if (src == end) break;
    }
    u8 ch = *src++;
    if (whitespace(ch)) continue;
    if (ch == '=' && ++d->pad <= 2) continue;
    if (d->pad || !sextet[ch]) { discard(d); return; }
    d->acc = (d->acc << 6) | (sextet[ch] - 1u);
    d->bits += 6;
    if (d->bits >= 8) {
      d->bits -= 8;
      *q++ = (u8)(d->acc >> d->bits);
    }
  }
  d->used = (size_t)(q - out);
}

static void enqueue(Decoder *d) {
  if (!d->used || d->invalid || d->bits == 6 || (d->pad && d->pad != d->bits / 2))
    return;
  u8 *replaced = NULL;
  os_unfair_lock_lock(&mu);
  if (owner && !pbq) pbq = dispatch_queue_create("hdr", NULL);
  if (owner && pbq) {
    bool schedule = !pending.size;
    replaced = pending.heap;
    pending.size = d->used;
    if (d->used <= sizeof pending.small) {
      memcpy(pending.small, d->heap ? d->heap : d->small, d->used);
      pending.heap = NULL;
    } else {
      pending.heap = d->heap;
      d->heap = NULL;
    }
    if (schedule) dispatch_async_f(pbq, NULL, copy_one);
  }
  os_unfair_lock_unlock(&mu);
  free(replaced);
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
  bool osc, escaped;
  Decoder decoder;
} Parser;

static Parser *parsers;
static _Atomic bool active;
// One terminal is the usual case. Reuse its empty parser and mutex, never
// the device identity, open descriptor, or any clipboard payload.
static Parser primary;
static bool primary_ready;

#ifdef __APPLE__
// Set the fallback at startup so the writable globals can all be zero-fill.
static dev_t tty_alias;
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

#if (defined(HDR_NEON) || defined(__SSE2__)) && !defined(HDR_SCALAR)
#define HDR_VECTOR_SCAN 1
typedef u8 Bytes16 __attribute__((vector_size(16)));

static inline Bytes16 load16(const u8 *s) {
  Bytes16 v;
  memcpy(&v, s, sizeof v);
  return v;
}

static inline bool any16(Bytes16 v) {
#ifdef HDR_NEON
  return vmaxvq_u8((uint8x16_t)v) != 0;
#else
  uint64_t words[2];
  memcpy(words, &v, sizeof words);
  return (words[0] | words[1]) != 0;
#endif
}

static inline Bytes16 match_header(const u8 *s, Bytes16 bracket) {
  return (Bytes16)((load16(s) == 27) & bracket & (load16(s + 2) == '5'));
}

static inline Bytes16 osc_control(Bytes16 x) {
  // Matches BEL(7) and CAN..ESC(24..27); ignores whitespace (\t, \n, \r, ' ').
  return (Bytes16)((x == 7) | ((Bytes16)(x - 24) <= 3));
}
#endif

// Return the length of the contiguous pass-through span, including OSC 0/8
// and other escapes. Only a complete header or its trailing prefix can stop it.
static size_t plain(const u8 *b, size_t n) {
  if (!n) return 0;
  const u8 *end = b + n, *cursor = b;
  while (cursor < end) {
#ifdef HDR_VECTOR_SCAN
    // Ordinary text and CSI color codes rarely contain ']'. Scan for ']' at
    // offset +1 first and verify "\033]5" only on a hit, preserving 2 trailing
    // bytes so split 1- or 2-byte prefixes still reach the exact check below.
    while (end - cursor >= 66) {
      Bytes16 m0 = load16(cursor + 1) == ']';
      Bytes16 m1 = load16(cursor + 17) == ']';
      Bytes16 m2 = load16(cursor + 33) == ']';
      Bytes16 m3 = load16(cursor + 49) == ']';
      if (__builtin_expect(any16(m0 | m1 | m2 | m3), 0)) {
        Bytes16 hit = match_header(cursor, m0) | match_header(cursor + 16, m1) |
                      match_header(cursor + 32, m2) | match_header(cursor + 48, m3);
        if (any16(hit)) break;
      }
      cursor += 64;
    }
    while (end - cursor >= 18) {
      Bytes16 m = load16(cursor + 1) == ']';
      if (__builtin_expect(any16(m), 0) && any16(match_header(cursor, m))) break;
      cursor += 16;
    }
#endif
    const u8 *esc = memchr(cursor, 27, (size_t)(end - cursor));
    if (!esc) break;
    size_t rest = (size_t)(end - esc);
    if (rest < HLEN) {
      if (!memcmp(esc, header, rest)) return (size_t)(esc - b);
      cursor = esc + 1;
      continue;
    }
    if (!memcmp(esc + 1, "]52;", 4)) return (size_t)(esc - b);
    cursor = esc + 1;
#ifndef HDR_VECTOR_SCAN
    // A header needs a '5' at offset two. Preserve shorter trailing prefixes.
    const u8 *five = memchr(cursor + 2, '5', rest - 3);
    cursor = (five ? five : end) - 2;
#endif
  }
  return n;
}

static void end_osc(Parser *p, bool commit) {
  if (commit) enqueue(&p->decoder);
  free(p->decoder.heap);
  p->decoder = (Decoder){0};
  p->osc = p->escaped = false;
}

// Skip blocks that cannot contain BEL, ESC, CAN or SUB, even when Base64 is
// line-wrapped with CR/LF, then stop at the exact terminator byte.
static size_t osc_span(const u8 *s, size_t n) {
  size_t i = 0;
#ifdef HDR_VECTOR_SCAN
  while (n - i >= 64) {
    Bytes16 hit = osc_control(load16(s + i)) | osc_control(load16(s + i + 16)) |
                  osc_control(load16(s + i + 32)) | osc_control(load16(s + i + 48));
    if (__builtin_expect(any16(hit), 0)) {
      size_t end = i + 64;
      for (; i < end; i++)
        if (s[i] == 7 || s[i] == 27 || s[i] == 24 || s[i] == 26) return i;
      continue;
    }
    i += 64;
  }
  while (n - i >= 16) {
    if (__builtin_expect(any16(osc_control(load16(s + i))), 0)) {
      size_t end = i + 16;
      for (; i < end; i++)
        if (s[i] == 7 || s[i] == 27 || s[i] == 24 || s[i] == 26) return i;
      continue;
    }
    i += 16;
  }
#endif
  for (; i < n; i++)
    if (s[i] == 7 || s[i] == 27 || s[i] == 24 || s[i] == 26) return i;
  return n;
}

// Commit input in order. A short write never consumes the rest of the span
// or runs a later clipboard operation. Prefix bytes accepted in a previous
// call belong to that call even if they now have to be written literally.
static ssize_t feed(Parser *p, int fd, const u8 *b, size_t n, size_t known, write_fn emit) {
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
      size_t span = osc_span(b + i, n - i);
      decode(&p->decoder, b + i, span);
      i += span;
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
    size_t k = known != SIZE_MAX ? known : plain(b + i, n - i);
    known = SIZE_MAX;
    if (k) {
      ssize_t w = emit(fd, b + i, k);
      if (w <= 0) return i ? (ssize_t)i : w;
      i += (size_t)w;
      if ((size_t)w < k) break;
    }
    // plain stopped at either the whole header or a trailing prefix.
    if (n - i < HLEN) {
      p->matched = n - i;
      i = n;
    } else {
      p->osc = true;
      i += HLEN;
    }
  }
  return (ssize_t)i;
}

static void free_parser(Parser *p) {
  pthread_mutex_destroy(&p->io);
  free(p->decoder.heap);
  if (p != &primary) free(p);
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
      if (!parsers && primary_ready) {
        p = &primary;
      } else {
        p = calloc(1, sizeof *p);
        if (p && pthread_mutex_init(&p->io, NULL)) { free(p); p = NULL; }
      }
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
  // While running, primary is immediately reusable after mu is released.
  bool dispose = retire && (p != &primary || !owner);
  pthread_mutex_unlock(&p->io);
  os_unfair_lock_unlock(&mu);
  if (dispose) free_parser(p);
  set_inside(false);
}

// Keep the cleanup scope (a setjmp boundary on glibc) local to the writes.
static ssize_t feedv(Parser *p, int fd, const struct iovec *v, int count,
                     int first, size_t prefix, write_fn emit, writev_fn many) {
  int error;
  ssize_t done;
  pthread_cleanup_push(release_parser, p);
  done = 0;
  p->fd = fd;
  for (int i = 0; i < count; i++) {
    // Keep adjacent literal vectors together even when the call also
    // contains an OSC. Stop before any complete or partial header.
    int end = i;
    size_t n = 0;
    if (!p->matched && !p->osc) {
      if (i < first) {
        // filter() already verified v[0..first-1] are plain.
        while (end < first) n += v[end++].iov_len;
      } else if (i + 1 < count && i > first) {
        while (end < count && plain(v[end].iov_base, v[end].iov_len) == v[end].iov_len)
          n += v[end++].iov_len;
      }
    }
    ssize_t r;
    if (end - i >= 2) {
      int start = i;
      i = end - 1;
      if (!n) continue;
      r = many(fd, v + start, end - start);
    } else if (end - i == 1 && i < first) {
      if (!n) continue;
      r = emit(fd, v[i].iov_base, n);
    } else {
      size_t known = (!p->matched && !p->osc && i == first) ? prefix : SIZE_MAX;
      n = v[i].iov_len;
      r = feed(p, fd, v[i].iov_base, n, known, emit);
    }
    if (r < 0) { if (!done) done = -1; break; }
    done += r;
    if ((size_t)r < n) break;
  }
  error = errno;
  pthread_cleanup_pop(1);
  if (done < 0) errno = error;
  return done;
}

// Filtered spans must use the caller's matching write or write$NOCANCEL.
static ssize_t filter(int fd, const struct iovec *v, int count, write_fn one, writev_fn many) {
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
  int first = 0;
  size_t prefix = 0;
  for (; first < count; first++) {
    prefix = plain(v[first].iov_base, v[first].iov_len);
    if (prefix < v[first].iov_len) break;
  }
  bool candidate = first < count;
  if (!total || (!candidate && !active)) goto direct;
  int saved = errno;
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
  ssize_t done = feedv(p, fd, v, count, first, prefix, one, many);
  int error = errno;
  errno = done < 0 ? error : saved;
  return done;

bypass:
  set_inside(false);
  errno = saved;
direct:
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
  if (fd < 0 || owner != getpid() || !active || inside())
    return close_fn ? close_fn(fd) : dup2(source, fd);
  int saved = errno;
  set_inside(true);
  Parser *p = acquire_parser(0, fd, false);
  if (!p) {
    set_inside(false);
    errno = saved;
    return close_fn ? close_fn(fd) : dup2(source, fd);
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
#ifdef __APPLE__
  // Darwin always closes the descriptor even when close(2) returns EINTR.
  bool replaced = result >= 0 || (close_fn && error == EINTR);
#else
  bool replaced = result >= 0;
#endif
  if (replaced && p->fd == fd) {
    if (change.pin >= 0) flush_held(p, change.pin);
    p->matched = p->sent = 0;
    end_osc(p, false);
    p->fd = -1;
  }
  pthread_cleanup_pop(1);
  errno = error;
  return result;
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
  tty_alias = stat("/dev/tty", &st) ? (dev_t)-1 : st.st_rdev;
#endif
  if (!pthread_key_create(&inside_key, NULL)) {
    primary_ready = pthread_mutex_init(&primary.io, NULL) == 0;
    owner = getpid();
  }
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
  dispatch_queue_t queue = pbq;
  os_unfair_lock_unlock(&mu);
  while (idle) {
    Parser *p = idle;
    idle = p->next;
    if (p->matched && p->fd >= 0) {
      int pin = fcntl(p->fd, F_DUPFD_CLOEXEC, 0);
      if (pin >= 0) { flush_held(p, pin); close_nocancel(pin); }
    }
    free_parser(p);
  }
  if (queue) dispatch_sync_f(queue, NULL, barrier);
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
