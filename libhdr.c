#include <ApplicationServices/ApplicationServices.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <os/lock.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

typedef unsigned char u8;
static os_unfair_lock mu;
static dispatch_queue_t pbq;
static pid_t pbq_pid;
static _Atomic uint64_t cb_gen;
static int tty, lfd = 1;
static u8 st, hl, ovf, *pay, fdc[1024];
static size_t plen, pcap;
static const u8 H[] = "\x1b]52;";

static int is_tty(int fd) {
  if (!tty || fd <= 0) return 0;
  if (fd >= 1024) return isatty(fd);
  if (!fdc[fd]) fdc[fd] = isatty(fd) ? 2 : 1;
  return fdc[fd] == 2;
}

static int wall(int fd, const void *p, size_t n) {
  for (const u8 *s = p; n; ) {
    ssize_t w = write(fd, s, n);
    if (w > 0) { s += w; n -= (size_t)w; }
    else if (errno != EINTR) return -1;
  }
  return 0;
}

static void osc_done(void) {
  u8 *sep = ovf ? NULL : memchr(pay, ';', plen);
  size_t len = plen; plen = ovf = 0;
  if (!sep) return;
  u8 *r = sep + 1, *p = r, *e = pay + len, *q = r;
  while (p < e && *p <= ' ') p++;
  if (p == e) return;
  unsigned acc = 0; int bits = 0;
  for (; p < e; p++) {
    if (*p <= ' ' || *p == '=') continue;
    int c = *p, v = c > 64 && c < 91 ? c - 65 : c > 96 && c < 123 ? c - 71 : c > 47 && c < 58 ? c + 4 : c == '+' ? 62 : c == '/' ? 63 : -1;
    if (v < 0) return;
    acc = (acc << 6) | (unsigned)v;
    if ((bits += 6) >= 8) { bits -= 8; *q++ = (u8)(acc >> bits); }
  }
  if (bits == 6) return;
  CFDataRef cf = CFDataCreate(NULL, r, (CFIndex)(q - r));
  if (!cf) return;
  if (pbq_pid != getpid()) { pbq = dispatch_queue_create("hdr", 0); pbq_pid = getpid(); }
  uint64_t gen = ++cb_gen;
  dispatch_async(pbq, ^{
    static PasteboardRef pb;
    if (gen == cb_gen) {
      if (!pb && PasteboardCreate(kPasteboardClipboard, &pb) != noErr) pb = NULL;
      if (pb) {
        PasteboardSynchronize(pb);
        if (PasteboardClear(pb) != noErr || PasteboardPutItemFlavor(pb, (PasteboardItemID)1, CFSTR("public.utf8-plain-text"), cf, 0) != noErr) {
          CFRelease(pb); pb = NULL;
          if (PasteboardCreate(kPasteboardClipboard, &pb) == noErr) {
            PasteboardClear(pb);
            PasteboardPutItemFlavor(pb, (PasteboardItemID)1, CFSTR("public.utf8-plain-text"), cf, 0);
          }
        }
      }
    }
    CFRelease(cf);
  });
}

static int clean(const u8 *b, size_t n) {
  if (!n) return 1;
  for (const u8 *p = b, *e = b + n, *x; (x = memchr(p, 27, (size_t)(e - p))); p = x + 1)
    if (x + 1 == e || x[1] == ']') return 0;
  return 1;
}

static int feed(int fd, const u8 *b, size_t n) {
  lfd = fd;
  for (size_t i = 0; i < n; ) {
    u8 c = b[i], t[2] = {27, c};
    const u8 *s = b + i; size_t rem = n - i;
    if (st == 0) {
      const u8 *x = memchr(s, 27, rem); size_t k = x ? (size_t)(x - s) : rem;
      if (wall(fd, s, k) < 0) return -1;
      if (!x) return 0;
      st = 1; i += k + 1;
    } else if (st == 1) {
      i++;
      if (c == ']') { hl = 0; st = 2; }
      else if (c == 27) { if (wall(fd, H, 1) < 0) return -1; }
      else { if (wall(fd, t, 2) < 0) return -1; st = 0; }
    } else if (st == 2) {
      i++;
      if (c == H[2 + hl]) { if (++hl == 3) { plen = ovf = 0; st = 3; } }
      else { if (wall(fd, H, 2 + hl) < 0) return -1; if (c == 27) st = 1; else { if (wall(fd, &c, 1) < 0) return -1; st = 0; } }
    } else if (st == 3) {
      const u8 *bel = memchr(s, 7, rem), *esc = memchr(s, 27, rem), *cut = bel && (!esc || bel < esc) ? bel : (esc ? esc : b + n);
      size_t k = (size_t)(cut - s), nk = plen + k;
      if (!ovf && k) {
        if (nk > (1u << 22)) { plen = 0; ovf = 1; }
        else {
          if (nk > pcap) { u8 *q = realloc(pay, nk * 2); if (!q) { plen = 0; ovf = 1; } else { pay = q; pcap = nk * 2; } }
          if (!ovf) { memcpy(pay + plen, s, k); plen = nk; }
        }
      }
      i = (size_t)(cut - b) + (cut < b + n);
      if (cut == bel) { osc_done(); st = 0; } else if (cut == esc) st = 4;
    } else {
      i++;
      if (c == '\\') { osc_done(); st = 0; }
      else { plen = ovf = 0; if (c == 27) st = 1; else { if (wall(fd, t, 2) < 0) return -1; st = 0; } }
    }
  }
  return 0;
}

extern int close_nocancel(int) __asm__("_close$NOCANCEL");
int hdr_close(int fd) { if ((unsigned)fd < 1024) fdc[fd] = 0; return close(fd); }
int hdr_close_nc(int fd) { if ((unsigned)fd < 1024) fdc[fd] = 0; return close_nocancel(fd); }
int hdr_dup2(int a, int b) { if ((unsigned)b < 1024) fdc[b] = 0; return dup2(a, b); }

ssize_t hdr_write(int fd, const void *b, size_t n) {
  if (!n || !is_tty(fd)) return write(fd, b, n);
  os_unfair_lock_lock(&mu);
  if (!st && clean(b, n)) { os_unfair_lock_unlock(&mu); return write(fd, b, n); }
  int r = feed(fd, b, n);
  os_unfair_lock_unlock(&mu);
  return r < 0 ? -1 : (ssize_t)n;
}

ssize_t hdr_writev(int fd, const struct iovec *v, int c) {
  if (c <= 0 || !is_tty(fd)) return writev(fd, v, c);
  os_unfair_lock_lock(&mu);
  const struct iovec *q = v, *e = v + c;
  if (!st) {
    while (q < e && clean(q->iov_base, q->iov_len)) q++;
    if (q == e) { os_unfair_lock_unlock(&mu); return writev(fd, v, c); }
  }
  ssize_t tot = 0;
  for (q = v; q < e; tot += (ssize_t)q++->iov_len)
    if (feed(fd, q->iov_base, q->iov_len) < 0) { os_unfair_lock_unlock(&mu); return -1; }
  os_unfair_lock_unlock(&mu);
  return tot;
}

__attribute__((constructor)) static void hdr_init(void) { tty = isatty(1) ? (fdc[1] = 2) : isatty(0); }

__attribute__((destructor)) static void hdr_fini(void) {
  if (tty) {
    os_unfair_lock_lock(&mu);
    if (st == 1 || st == 2) wall(lfd, H, st == 1 ? 1 : 2 + hl);
    st = 0; tty = 0;
    os_unfair_lock_unlock(&mu);
  }
  if (pbq_pid == getpid()) dispatch_sync(pbq, ^{});
}

#define IP(f) __attribute__((used, section("__DATA,__interpose"))) static const void *_i_##f[2] = {(void *)(uintptr_t)hdr_##f, (void *)(uintptr_t)f};
#define IP2(h, o) __attribute__((used, section("__DATA,__interpose"))) static const void *_i_##h[2] = {(void *)(uintptr_t)h, (void *)(uintptr_t)o};
IP(write) IP(writev) IP(close) IP(dup2) IP2(hdr_close_nc, close_nocancel)
