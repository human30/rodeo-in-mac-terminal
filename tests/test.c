// Exercise the interposed functions directly, with a manually drained serial queue.
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif

#define HDR_TEST
typedef pthread_mutex_t os_unfair_lock;
#define OS_UNFAIR_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define os_unfair_lock_lock pthread_mutex_lock
#define os_unfair_lock_unlock pthread_mutex_unlock
typedef int dispatch_queue_t;
#define dispatch_queue_create(label, attr) 1
static void (*job)(void *);
static int scheduled;
static void dispatch_async_f(int queue, void *ctx, void (*fn)(void *)) {
  assert(queue && !ctx && !job);
  scheduled++;
  job = fn;
}
static void run_job(void) {
  assert(job);
  void (*fn)(void *) = job;
  job = NULL;
  fn(NULL);
}
static void dispatch_sync_f(int queue, void *ctx, void (*fn)(void *)) {
  assert(queue);
  while (job) run_job();
  fn(ctx);
}
typedef long CFIndex;
typedef char *CFDataRef;
static int live, created, transferred;
static size_t last_size;
static CFDataRef CFDataCreate(void *a, const unsigned char *p, CFIndex n) {
  assert(!a && n > 0);
  char *copy = malloc(n + 1);
  assert(copy);
  memcpy(copy, p, n);
  copy[n] = 0;
  live++;
  created++;
  last_size = (size_t)n;
  return copy;
}
#define kCFAllocatorMalloc ((void *)1)
static CFDataRef CFDataCreateWithBytesNoCopy(void *a, unsigned char *p, CFIndex n, void *allocator) {
  assert(!a && allocator == kCFAllocatorMalloc && n > 0);
  live++;
  created++;
  transferred++;
  last_size = (size_t)n;
  return (char *)p;
}
static void CFRelease(CFDataRef data) { free(data); live--; }
static char clipboard[64];
static void paste(CFDataRef data) {
  // Large binary payloads are checked via pending before the worker runs.
  if (last_size < sizeof clipboard) {
    memcpy(clipboard, data, last_size);
    clipboard[last_size] = 0;
  }
}

static int inject, calls, interrupted, short_write;
static int blocked = -1, entered[2], resume[2];
static ssize_t quota = -1;
static ssize_t test_write(int fd, const void *buf, size_t n) {
  calls++;
  if (blocked >= 0 && fd == blocked) {
    char c = 0;
    assert(write(entered[1], &c, 1) == 1);
    assert(read(resume[0], &c, 1) == 1);
  }
  if (interrupted) { interrupted = 0; errno = EINTR; return -1; }
  if (short_write && n > 1) n = 1;
  if (inject) {
    inject = 0;
    raise(SIGUSR1);
  }
  if (quota == 0) { errno = EAGAIN; return -1; }
  if (quota > 0 && n > (size_t)quota) n = quota;
  ssize_t r = write(fd, buf, n);
  if (quota > 0 && r > 0) quota -= r;
  return r;
}
static int nc_calls;
static ssize_t write_nocancel(int fd, const void *buf, size_t n) {
  nc_calls++;
  return test_write(fd, buf, n);
}
#define close_nocancel close
static int vector_calls;
static ssize_t writev_nocancel(int fd, const struct iovec *v, int count) {
  vector_calls++;
  if (quota < 0) return writev(fd, v, count);
  if (quota == 0) { errno = EAGAIN; return -1; }
  struct iovec clipped[IOV_MAX];
  size_t remaining = (size_t)quota;
  int i = 0;
  for (; i < count && remaining; i++) {
    clipped[i] = v[i];
    if (clipped[i].iov_len > remaining) clipped[i].iov_len = remaining;
    remaining -= clipped[i].iov_len;
  }
  ssize_t r = writev(fd, clipped, i);
  if (r > 0) quota -= r;
  return r;
}
#include <sys/stat.h>
static int stats;
static int test_fstat(int fd, struct stat *st) { stats++; return fstat(fd, st); }
static int allocations;
static void *test_calloc(size_t n, size_t size) {
  allocations++;
  return calloc(n, size);
}
static void *test_realloc(void *p, size_t n) {
  allocations++;
  return realloc(p, n);
}
#define calloc test_calloc
#define realloc test_realloc
#define write test_write
#define fstat test_fstat
#include "../libhdr.c"
#undef fstat
#undef write
#undef calloc
#undef realloc

#define SEND(fd, text) assert(hdr_write(fd, text, sizeof(text)-1) == (ssize_t)sizeof(text)-1)
#define HELLO "\033]52;c;aGVsbG8=\007"
#define QUERY "\033]52;c;?\033\\"
#define LINK "\033]8;;url\033\\text\033]8;;\033\\"
static void expect(int fd, const char *s) {
  char buf[256];
  struct pollfd p = {fd, POLLIN, 0};
  while (*s) {
    assert(poll(&p, 1, 1000) == 1);
    ssize_t n = read(fd, buf, sizeof buf);
    assert(n > 0 && (size_t)n <= strlen(s) && !memcmp(buf, s, n));
    s += n;
  }
  assert(poll(&p, 1, 0) == 0);
}

// A simple prefix oracle checks all length-0..8 strings over the five
// distinct header bytes and one representative of every other byte.
static void check_scan(unsigned char *b, size_t n) {
  size_t expected = 0;
  while (expected < n) {
    size_t left = n - expected;
    if (!memcmp(b + expected, header, left < HLEN ? left : HLEN)) break;
    expected++;
  }
  assert(plain(b, n) == expected);
  if (n < 8) {
    for (size_t i = 0; i < sizeof header; i++) {
      b[n] = header[i];
      check_scan(b, n + 1);
    }
  }
}

static void scan_boundaries(void) {
  // Exercise the fast path after a color escape, including unaligned
  // headers that start in the final two bytes of a 64-byte scan.
  u8 buf[256];
  for (size_t i = 0; i < 192; i++) {
    memset(buf, '5', sizeof buf);
    buf[0] = 27;
    assert(plain(buf, sizeof buf) == sizeof buf);
    memcpy(buf + i, header, HLEN);
    for (size_t k = 1; k <= HLEN; k++) assert(plain(buf, i+k) == i);
    assert(plain(buf, sizeof buf) == i);
    buf[i] = '[';
    assert(plain(buf, sizeof buf) == sizeof buf);
    buf[i] = ']';
    assert(plain(buf, sizeof buf) == sizeof buf);
    // Also exercise the 16-byte and 64-byte SIMD paths without a leading ']'.
    memset(buf, 'x', sizeof buf);
    memcpy(buf + i, header, HLEN);
    for (size_t k = 1; k <= HLEN; k++) assert(plain(buf, i+k) == i);
    assert(plain(buf, sizeof buf) == i);
  }
}

// Independent bit-at-a-time reference, including optional padding. A value
// of zero means that nothing should be submitted to the clipboard.
static size_t reference(const u8 *src, size_t n, u8 *out) {
  const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  unsigned bits = 0, pad = 0, value = 0;
  size_t len = 0;
  for (size_t i = 0; i < n; i++) {
    if (src[i] == ' ' || (src[i] >= '\t' && src[i] <= '\r')) continue;
    if (src[i] == '=') { pad++; continue; }
    const char *found = memchr(alphabet, src[i], 64);
    if (pad || !found) return 0;
    value = value << 6 | (unsigned)(found - alphabet);
    bits += 6;
    if (bits >= 8) { bits -= 8; out[len++] = (u8)(value >> bits); }
  }
  return bits == 6 || (pad && pad != bits / 2) ? 0 : len;
}

static void check_decode(const u8 *b, size_t n, size_t split_at) {
  u8 expected[256];
  size_t len = reference(b, n, expected);
  Parser p = {0};
  decode(&p.decoder, (const u8 *)"c;", 2);
  decode(&p.decoder, b, split_at);
  decode(&p.decoder, b + split_at, n - split_at);
  end_osc(&p, true);
  if (!len) { assert(!job && !live); return; }
  assert(job && !live && pending.size == len);
  assert(!memcmp(pending.heap ? pending.heap : pending.small, expected, len));
  run_job();
}

static void decoder_cases(int s) {
  u8 block[192];
  memset(block, 'A', sizeof block);
  // Check each possible byte in every lane, including non-ASCII and NUL.
  for (size_t i = 0; i < 64; i++) {
    for (int x = 0; x < 256; x++) {
      block[64 + i] = (u8)x;
      check_decode(block, sizeof block, 0);
    }
    block[64 + i] = 'A';
  }
  for (size_t i = 0; i < sizeof block; i++) {
    block[i] = (i % 4 == 0 ? 27 : i % 4 == 1 ? 24 : i % 4 == 2 ? 26 : 7);
    assert(osc_span(block, sizeof block) == i);
    // Byte 25 (EM) sits between CAN(24) and SUB(26) and must not terminate.
    block[i] = (i % 3 == 0 ? '\n' : i % 3 == 1 ? '\r' : 25);
    assert(osc_span(block, sizeof block) == sizeof block);
    block[i] = 'A';
  }
  for (size_t i = 0; i < sizeof block; i++) block[i] = (u8)"a9Z/+1cX"[i % 8];
  // Exercise 60-char, 76-char, CRLF-wrapped, and mid-quantum whitespace Base64.
  for (size_t stride = 58; stride <= 78; stride += 2) {
    u8 wrapped[256];
    size_t wlen = 0;
    for (size_t i = 0; i < 180; i++) {
      wrapped[wlen++] = block[i];
      if ((i + 1) % stride == 0) { wrapped[wlen++] = '\r'; wrapped[wlen++] = '\n'; }
    }
    check_decode(wrapped, wlen, 0);
    check_decode(wrapped, wlen, stride + 1);
  }
  block[66] = '\n';
  block[133] = ' ';
  block[190] = block[191] = '=';
  // Two spaces leave 188 alphabet bytes, so test both omitted and
  // explicitly padded endings after inserting two more alphabet bytes.
  for (size_t i = 0; i <= sizeof block; i++) {
    if (i <= 190) check_decode(block, 190, i);
    block[66] = 'x';
    block[133] = 'Y';
    check_decode(block, sizeof block, i);
    block[66] = '\n';
    block[133] = ' ';
  }
  // Separate trailing padding or whitespace must not allocate or reallocate.
  int before_alloc = allocations;
  SEND(s, "\033]52;c;");
  char inline47[62];
  memset(inline47, 'A', sizeof inline47);
  assert(hdr_write(s, inline47, sizeof inline47) == sizeof inline47);
  SEND(s, "==  \007");
  assert(allocations == before_alloc && pending.size == 46 && !pending.heap);
  run_job();

  char heap_chunk[126];
  memset(heap_chunk, 'A', sizeof heap_chunk);
  SEND(s, "\033]52;c;");
  assert(hdr_write(s, heap_chunk, sizeof heap_chunk) == sizeof heap_chunk);
  int after_body_alloc = allocations;
  assert(after_body_alloc > before_alloc);
  SEND(s, "==\n\007");
  assert(allocations == after_body_alloc && pending.size == 94 && pending.heap);
  run_job();

  int before = transferred;
  static u8 huge[LIMIT];
  memset(huge, 'A', sizeof huge);
  SEND(s, "\033]52;c;");
  assert(hdr_write(s, huge, LIMIT-2) == LIMIT-2);
  SEND(s, "\007");
  assert(pending.heap && pending.size == (LIMIT-2)*6/8);
  for (size_t i = 0; i < pending.size; i++) assert(pending.heap[i] == 0);
  run_job();
  assert(transferred == before+1 && last_size == (LIMIT-2)*6/8);
  SEND(s, "\033]52;c;");
  assert(hdr_write(s, huge, LIMIT-1) == LIMIT-1);
  SEND(s, "\007");
  assert(!live && !job && !active);
}

static void split(int m, int s) {
  const char text[] = "a\033]5x" HELLO LINK "\033]52;c; Y W I \033\\b";
  const size_t len = sizeof text - 1;
  for (size_t i = 0; i <= len; i++) {
    struct iovec v[] = {{(void *)text,i},{NULL,0},{(void *)(text+i),len-i}};
    assert(hdr_writev(s, v, 3) == (ssize_t)len);
    expect(m, "a\033]5x" LINK "b");
    assert(job && pending.size && !live);
    run_job();
    assert(!strcmp(clipboard,"ab") && !live);
  }
  for (size_t i = 0; i < len; i++) assert(hdr_write(s, text+i, 1) == 1);
  expect(m, "a\033]5x" LINK "b");
  run_job();
  assert(!strcmp(clipboard,"ab"));
  int before_allocations = allocations, before_data = created;
  for (int i = 0; i < 1000; i++) {
    SEND(s, HELLO);
    SEND(s, QUERY);
    assert(job && pending.size && !live);
  }
  assert(created == before_data);
  assert(allocations == before_allocations); // no parser or body allocations
  run_job();
  assert(!strcmp(clipboard, "hello") && live == 0 && created == before_data+1);
  int before = scheduled;
  SEND(s, "\033]52;c;===\007\033]52;c;aA=A\007\033]52;c;YQ=\007\033]52;c;?\007\033]52;c;\007");
  SEND(s, "\033]52;c;");
  static char huge[1<<22];
  memset(huge, 'A', sizeof huge);
  assert(hdr_write(s, huge, sizeof huge) == sizeof huge);
  SEND(s, "\007ok");
  assert(scheduled == before);
  expect(m, "ok");
  calls = stats = 0;
  SEND(s, LINK);
  SEND(s, "plain");
  int p[2];
  assert(!pipe(p));
  SEND(p[1], "pipe");
  assert(calls == 3 && stats == 0); // nothing pending: no extra system call
  expect(m, LINK "plain");
  expect(p[0], "pipe");
  close(p[0]); close(p[1]);
}

static void interrupted_sequences(int m, int s) {
  int before = scheduled;
  // CAN and SUB must stop consuming ordinary output, even across writes.
  SEND(s, "\033]52;c;YQ==");
  SEND(s, "\030after CAN\033]52;c;YWJj\032after SUB");
  expect(m, "after CANafter SUB");
  SEND(s, "\033]52;c;YmFk\033");
  SEND(s, "[0m" QUERY "visible");
  expect(m, "\033[0mvisible");
  // A buffer of ST-terminated queries used to rescan its entire tail per OSC.
  size_t n = sizeof(QUERY) - 1;
  static char batch[65536 * (sizeof(QUERY) - 1)];
  for (size_t i = 0; i < sizeof batch; i += n) memcpy(batch + i, QUERY, n);
  assert(hdr_write(s, batch, sizeof batch) == sizeof batch);
  assert(scheduled == before && !job && !active);
  SEND(s, HELLO "ok");
  expect(m, "ok");
  run_job();
  assert(!strcmp(clipboard, "hello"));
}

static void invalid_writes(int m, int s) {
  int rd = open(ttyname(s), O_RDONLY | O_NOCTTY);
  assert(rd >= 0);
  int before = scheduled;
  assert(hdr_write(rd, HELLO, sizeof(HELLO)-1) == -1 && errno == EBADF);
  SEND(s, "\033]5");
  struct iovec tail = {"2;c;YQ==\007", 9};
  assert(hdr_writev(rd, &tail, 1) == -1 && errno == EBADF);
  SEND(s, "2;c;?\007");
  assert(!hdr_close(rd));
  assert(scheduled == before && !job && !active);
  expect(m, "");

  // Leave invalid buffers to the kernel. Never dereference them in the filter.
  struct iovec bad = {NULL, 1};
  assert(hdr_write(s, NULL, 1) == -1 && errno == EFAULT);
  assert(hdr_writev(s, &bad, 1) == -1 && errno == EFAULT);
  assert(hdr_writev(s, NULL, 1) == -1 && errno == EFAULT);
#ifdef __APPLE__
  struct iovec huge[] = {{"a", INT_MAX}, {"b", 1}};
  assert(hdr_write(s, "x", (size_t)INT_MAX + 1) == -1 && errno == EINVAL);
  assert(hdr_writev(s, huge, 2) == -1 && errno == EINVAL);
#endif
  expect(m, "");
}

static void partial(int m, int s) {
  const char text[] = "abc" HELLO "DEF";
  size_t len = sizeof text - 1;
  struct iovec grouped[] = {{"a",1}, {NULL,0}, {"bc",2}, {HELLO,sizeof(HELLO)-1},
                            {"D",1}, {"EF",2}};
  for (int i = 0; i <= 6; i++) {
    int before = scheduled;
    vector_calls = 0;
    quota = i;
    ssize_t r = hdr_writev_nc(s, grouped, 6);
    assert(vector_calls == (i >= 3 ? 2 : 1));
    if (!i) { assert(r == -1 && errno == EAGAIN); r = 0; }
    assert(r == i + (i >= 3 ? (ssize_t)sizeof(HELLO)-1 : 0));
    assert(scheduled == before + (i >= 3));
    quota = -1;
    assert(hdr_write(s, text+r, len-r) == (ssize_t)len-r);
    expect(m, "abcDEF");
    assert(scheduled == before + 1);
    run_job();
  }
  for (int i = 0; i <= 6; i++) {
    int before = scheduled;
    quota = i;
    ssize_t r = hdr_write(s, text, len);
    if (!i) { assert(r == -1 && errno == EAGAIN); r = 0; }
    assert(r == i + (i >= 3 ? (ssize_t)sizeof(HELLO)-1 : 0));
    quota = -1;
    assert(hdr_write(s, text+r, len-r) == (ssize_t)len-r);
    expect(m, "abcDEF");
    assert(scheduled == before + 1);
    run_job();
  }
  SEND(s, "\033]5");
  quota = 0;
  assert(hdr_write(s,"x",1) == -1 && errno == EAGAIN);
  quota = 1;
  assert(hdr_write(s,"x",1) == -1 && errno == EAGAIN);
  quota = -1;
  SEND(s, "x");
  expect(m, "\033]5x");
  struct iovec v[] = {{"Hi" HELLO,2+sizeof(HELLO)-1},{"Bye",3}};
  quota = 3;
  assert(hdr_writev(s, v, 2) == (ssize_t)sizeof(HELLO)-1+3);
  quota = -1;
  SEND(s,"ye");
  expect(m, "HiBye");
  run_job();
}

static void nonblocking(int m, int s) {
  int flags = fcntl(s,F_GETFL);
  assert(flags >= 0 && !fcntl(s,F_SETFL,flags|O_NONBLOCK));
  static char buf[256*1024];
  memset(buf,'X',sizeof buf);
  int before = scheduled;
  struct iovec v[] = {{HELLO,sizeof(HELLO)-1},{buf,sizeof buf}};
  ssize_t r = hdr_writev(s,v,2);
  assert(r > (ssize_t)sizeof(HELLO)-1 && r < (ssize_t)sizeof buf);
  size_t sent = r - (sizeof(HELLO)-1), got = 0;
  while (got < sizeof buf) {
    char out[4096];
    if (got < sent) {
      r = read(m,out,sizeof out);
      assert(r > 0 && (size_t)r <= sent-got && !memcmp(buf,out,r));
      got += r;
    } else {
      struct pollfd ready = {s, POLLOUT, 0};
      assert(poll(&ready, 1, 1000) == 1);
    }
    if (sent < sizeof buf) {
      r = hdr_write(s,buf+sent,sizeof buf-sent);
      assert(r > 0 || (r < 0 && errno == EAGAIN));
      if (r > 0) sent += r;
    }
  }
  assert(!fcntl(s,F_SETFL,flags));
  assert(scheduled == before+1);
  run_job();
  assert(!strcmp(clipboard,"hello"));
}

static void replacement(int m, int s) {
  int hole = dup(s);
  assert(hole >= 0 && !close(hole));
  SEND(s, "\033]5");
  assert(hdr_dup2(-1, s) == -1 && errno == EBADF);
  assert(hdr_dup2(s, -1) == -1 && errno == EBADF);
  assert(hdr_dup2(hole, s) == -1 && errno == EBADF);
  assert(hdr_dup2(s, s) == s);
  SEND(s, "2;c;YQ==\007");
  expect(m, "");
  run_job();
  assert(!strcmp(clipboard, "a"));

  int alias = dup(s);
  assert(alias >= 0);
  SEND(alias, "\033]52");
  short_write = interrupted = 1;
  assert(hdr_close_nc(alias) == 0);
  short_write = 0;
  expect(m, "\033]52");

  nc_calls = 0;
  const char text[] = "x" QUERY "y";
  assert(hdr_write_nc(s, text, sizeof text-1) == sizeof text-1);
  struct iovec v[] = {{"A" QUERY, sizeof(QUERY)}, {"B", 1}};
  assert(hdr_writev_nc(s, v, 2) == (ssize_t)sizeof(QUERY)+1);
  assert(nc_calls == 4);
  expect(m, "xyAB");
}

static int cleanup_inside = -1;
static void check_cleanup_inside(void *unused) {
  (void)unused;
  cleanup_inside = inside();
}

static void *blocked_writer(void *unused) {
  (void)unused;
  pthread_cleanup_push(check_cleanup_inside, NULL);
  SEND(blocked, QUERY "text");
  pthread_cleanup_pop(0);
  return NULL;
}

static void parallel_output(int m, int s) {
  int m2, s2;
  assert(!openpty(&m2, &s2, NULL, NULL, NULL));
  assert(!pipe(entered) && !pipe(resume));
  blocked = s;
  cleanup_inside = -1;
  pthread_t writer;
  assert(!pthread_create(&writer, NULL, blocked_writer, NULL));
  char c;
  assert(read(entered[0], &c, 1) == 1);
  // Neither the blocked write nor cancelling its thread may strand a lock.
  // Plain vectors on another terminal still batch in one writev call.
  vector_calls = 0;
  struct iovec plain_v[] = {{"in", 2}, {"dep", 3}};
  assert(hdr_writev_nc(s2, plain_v, 2) == 5 && vector_calls == 1);
  SEND(s2, QUERY "endent");
  expect(m2, "independent");
  assert(!hdr_close(s2));
  assert(!pthread_cancel(writer));
  void *result;
  assert(!pthread_join(writer, &result) && result == PTHREAD_CANCELED);
  assert(cleanup_inside == 0);
  blocked = -1;
  SEND(s, QUERY "resumed");
  expect(m, "resumed");
  assert(!active);
  close(entered[0]); close(entered[1]); close(resume[0]); close(resume[1]);
  close(m2);
}

static int sigfd;
static void handler(int sig) {
  (void)sig;
  (void)hdr_write(sigfd,"!",1);
}
static void terminals(int m, int s) {
  int m2,s2,alias = dup(s);
  assert(alias >= 0 && !openpty(&m2,&s2,NULL,NULL,NULL));
  SEND(s,"\033]52;c;aG");
  SEND(s2,"ERROR");
  SEND(alias,"VsbG8=\007");
  expect(m2,"ERROR");
  run_job();
  assert(!strcmp(clipboard,"hello"));
  struct termios t;
  assert(!tcgetattr(s2,&t));
  cfmakeraw(&t);
  assert(!tcsetattr(s2,TCSANOW,&t));
  SEND(m2,"\033");
  expect(s2,"\033");
  SEND(m2,HELLO);
  expect(s2,HELLO);
  sigfd = s;
  assert(signal(SIGUSR1,handler) != SIG_ERR);
  inject = 1;
  SEND(s,"a" HELLO);
  expect(m,"!a");
  run_job();
  int p[2];
  assert(!pipe(p));
  SEND(alias,"\033]5");
  assert(hdr_dup2(p[1],alias)==alias); // held bytes go out before the swap
  expect(m,"\033]5");
  SEND(alias,HELLO);
  expect(p[0],HELLO);
  int held = dup(s);
  assert(held >= 0);
  SEND(held,"x\033");
  expect(m,"x");
  assert(hdr_close(held) == 0);
  expect(m,"\033");
  SEND(s,"normal");
  expect(m,"normal");
  int other = dup(s);
  assert(other >= 0);
  SEND(other,"\033]52;c;");
  assert(hdr_close(other) == 0);
  SEND(s,"after close");
  expect(m,"after close");
  SEND(s2,"\033]5");
  assert(dup2(p[1],s2)==s2); // deliberately bypass the hook
  assert(hdr_close(s2) == 0); // the number now names a pipe: write nothing
  expect(p[0],"");
  SEND(s,"\033]");
  hdr_fini();
  expect(p[0],"");
  expect(m,"\033]");
  close(p[0]); close(p[1]); close(alias); close(m2);
}

int main(void) {
  alarm(15);
  unsigned char input[8];
  check_scan(input, 0);
  scan_boundaries();
  int m,s;
  assert(!openpty(&m,&s,NULL,NULL,NULL));
  decoder_cases(s);
  partial(m,s);
  nonblocking(m,s);
  split(m,s);
  interrupted_sequences(m,s);
  invalid_writes(m,s);
  replacement(m,s);
  parallel_output(m,s);
  terminals(m,s);
  assert(!job && !live);
  close(m); close(s);
  puts("PTY, write/writev retries, OSC 52, clipboard queue, signals and fd reuse passed");
}
