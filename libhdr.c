#define _DARWIN_C_SOURCE
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#define ENV (*_NSGetEnviron())
#define FN(x) hdr_##x
#define RW write
#define RWV writev
#define RC close
#else
#include <dlfcn.h>
extern char **environ;
#define ENV environ
#define FN(x) x
static ssize_t (*rwp)(int, const void *, size_t), (*rwvp)(int, const struct iovec *, int); static int (*rcp)(int);
static ssize_t RW(int f, const void *b, size_t n) { if (!rwp) rwp = dlsym(RTLD_NEXT, "write"); return rwp(f, b, n); }
static ssize_t RWV(int f, const struct iovec *v, int c) { if (!rwvp) rwvp = dlsym(RTLD_NEXT, "writev"); return rwvp(f, v, c); }
static int RC(int f) { if (!rcp) rcp = dlsym(RTLD_NEXT, "close"); return rcp(f); }
#endif
typedef unsigned char u8;
static pthread_mutex_t fmu = PTHREAD_MUTEX_INITIALIZER, cmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ccv = PTHREAD_COND_INITIALIZER; static pthread_t cthr; static pid_t tpid; static int tty, cstop, cfails, hasp, lfd = 1;
static u8 st, hl, ovf, *pay, *pend, fdc[1024]; static size_t plen, pcap, pn; static char clast[256];
static long long ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static const char *ev(const char *a, const char *b, const char *d) { const char *v = getenv(a); return (v && *v) ? v : ((v = getenv(b)) && *v ? v : d); }
static int is_tty(int fd) { if (!tty || fd <= 0) return 0; if (fd >= 1024) return isatty(fd); u8 k = fdc[fd]; if (!k) k = fdc[fd] = isatty(fd) ? 2 : 1; return k == 2; }
static int wall(int fd, const void *p, size_t n) { for (const u8 *s = p; n; ) { ssize_t w = RW(fd, s, n); if (w > 0) { s += w; n -= (size_t)w; } else if (errno != EINTR) return -1; } return 0; }
static void run_pb(u8 *d, size_t len) {
    const char *bin = ev("HDR_PBCOPY", "RODEO_MAC_PBCOPY", "/usr/bin/pbcopy"), *dbg = ev("HDR_DEBUG", "RODEO_MAC_DEBUG", NULL);
    int p[4] = {-1, -1, -1, -1}, to = 0, ws = 0; char eb[128] = {0}, t[64], *av[] = {(char *)bin, NULL}; size_t en = 0, off = 0, ec = 0, k = 0;
    if (pipe(p) < 0 || pipe(p + 2) < 0) { for (int i = 0; i < 4; i++) { if (p[i] >= 0) RC(p[i]); } return; }
    for (int i = 0; i < 4; i++) { fcntl(p[i], F_SETFD, FD_CLOEXEC); if (i == 1 || i == 2) fcntl(p[i], F_SETFL, O_NONBLOCK); }
#ifdef F_SETNOSIGPIPE
    fcntl(p[1], F_SETNOSIGPIPE, 1);
#endif
    posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa); posix_spawn_file_actions_adddup2(&fa, p[0], 0); posix_spawn_file_actions_adddup2(&fa, p[3], 2); posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    while (ENV && ENV[ec]) { ec++; } char **ne = malloc((ec + 3) * sizeof(*ne)); for (size_t i = 0; i < ec; i++) { if (strncmp(ENV[i], "LC_ALL=", 7) && strncmp(ENV[i], "LC_CTYPE=", 9) && strncmp(ENV[i], "DYLD_INSERT_LIBRARIES=", 22) && strncmp(ENV[i], "LD_PRELOAD=", 11)) ne[k++] = ENV[i]; }
    if (!getenv("LANG") || !*getenv("LANG")) { ne[k++] = "LANG=en_US.UTF-8"; } ne[k++] = "LC_CTYPE=UTF-8"; ne[k] = NULL; pid_t pid = 0; int sr = posix_spawnp(&pid, bin, &fa, NULL, av, ne); posix_spawn_file_actions_destroy(&fa); free(ne); RC(p[0]); RC(p[3]);
    struct pollfd pf[2] = {{len ? p[1] : (RC(p[1]), -1), POLLOUT, 0}, {p[2], POLLIN, 0}};
    if (!sr) for (long long end = ms() + 2000; pf[0].fd >= 0 || pf[1].fd >= 0; ) {
        int rem = (int)(end - ms()), pr = rem > 0 ? poll(pf, 2, rem) : 0; if (pr <= 0) { if (pr < 0 && errno == EINTR) continue; kill(pid, SIGKILL); to = 1; break; }
        if (pf[0].revents) { ssize_t w = RW(pf[0].fd, d + off, len - off); if (w > 0) off += (size_t)w; if (off >= len || (w < 0 && errno != EAGAIN && errno != EINTR)) { RC(pf[0].fd); pf[0].fd = -1; } }
        if (pf[1].revents) { ssize_t r = en < sizeof(eb) - 1 ? read(pf[1].fd, eb + en, sizeof(eb) - 1 - en) : read(pf[1].fd, t, sizeof(t)); if (r > 0) { if (en < sizeof(eb) - 1) en += (size_t)r; } else if (!r || (errno != EAGAIN && errno != EINTR)) { RC(pf[1].fd); pf[1].fd = -1; } }
    }
    for (int i = 0; i < 2; i++) { if (pf[i].fd >= 0) RC(pf[i].fd); } if (!sr) { while (waitpid(pid, &ws, 0) < 0 && errno == EINTR) {} }
    for (size_t i = 0; i < en; i++) { if (eb[i] == '\r' || eb[i] == '\n') eb[i] = ' '; } int bad = sr || to || !WIFEXITED(ws) || WEXITSTATUS(ws), dfd = dbg ? open(dbg, O_CREAT | O_APPEND | O_WRONLY, 0600) : -1;
    if (bad) { cfails++; if (sr) snprintf(clast, sizeof(clast), "%s", strerror(sr)); else snprintf(clast, sizeof(clast), "%s %d %s", to ? "timeout" : "exit", to ? 2 : (WIFEXITED(ws) ? WEXITSTATUS(ws) : 128 + WTERMSIG(ws)), eb); }
    if (dfd >= 0) { char ts[32]; time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm); strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S%z", &tm); dprintf(dfd, "%s status=%s bytes=%zu%s%s\n", ts, to ? "timeout" : (bad ? "failed" : "ok"), len, bad ? " detail=" : "", bad ? clast : ""); RC(dfd); }
}
static void *cb_loop(void *a) { (void)a; sigset_t sm; sigemptyset(&sm); sigaddset(&sm, SIGPIPE); pthread_sigmask(SIG_BLOCK, &sm, NULL); for (;;) { pthread_mutex_lock(&cmu); while (!hasp && !cstop) pthread_cond_wait(&ccv, &cmu); if (!hasp && cstop) { pthread_mutex_unlock(&cmu); return NULL; } u8 *d = pend; size_t n = pn; pend = NULL; pn = hasp = 0; pthread_mutex_unlock(&cmu); run_pb(d, n); free(d); } }
static void osc_done(void) {
    static const char B[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"; u8 *sep = ovf ? NULL : memchr(pay, ';', plen); size_t l = plen, o = 0; plen = ovf = 0; if (!sep) return;
    u8 *p = sep + 1, *e = pay + l; while (p < e && *p <= ' ') { p++; } while (e > p && e[-1] <= ' ') { e--; } if (p == e || (e - p == 1 && *p == '?')) return;
    unsigned acc = 0; int bits = 0; for (; p < e; p++) { if (*p > ' ' && *p != '=') { const char *q = strchr(B, *p); if (!q) return; acc = (acc << 6) | (unsigned)(q - B); bits += 6; if (bits >= 8) { bits -= 8; sep[1 + o++] = (u8)(acc >> bits); } } }
    u8 *cp = bits == 6 ? NULL : malloc(o ? o : 1); if (!cp) return; else if (o) memcpy(cp, sep + 1, o);
    pthread_mutex_lock(&cmu); free(pend); pend = cp; pn = o; hasp = 1; if (tpid != getpid()) { cstop = 0; if (!pthread_create(&cthr, NULL, cb_loop, NULL)) tpid = getpid(); } pthread_cond_signal(&ccv); pthread_mutex_unlock(&cmu);
}
static int clean(const u8 *b, size_t n) { for (const u8 *p = b, *e = b + n, *x; (x = memchr(p, 27, (size_t)(e - p))); p = x + 1) { if (x + 1 == e || x[1] == ']') return 0; } return 1; }
static int feed(int fd, const u8 *b, size_t n) { lfd = fd; for (size_t i = 0; i < n; ) { u8 c = b[i];
    if (!st) { const u8 *x = memchr(b + i, 27, n - i); size_t k = x ? (size_t)(x - (b + i)) : n - i; if (k && wall(fd, b + i, k) < 0) return -1; if (!x) return 0; st = 1; i += k + 1; }
    else if (st == 1) { i++; if (c == ']') { hl = 0; st = 2; } else if (c == 27) { if (wall(fd, "\x1b", 1) < 0) return -1; } else { u8 t[2] = {27, c}; if (wall(fd, t, 2) < 0) return -1; st = 0; } }
    else if (st == 2) { i++; if (c == (u8)"52;"[hl]) { if (++hl == 3) { plen = ovf = 0; st = 3; } } else { if (wall(fd, "\x1b]", 2) < 0 || (hl && wall(fd, "52;", hl) < 0)) return -1; if (c == 27) st = 1; else { if (wall(fd, &c, 1) < 0) return -1; st = 0; } } }
    else if (st == 3) { const u8 *s = b + i, *bel = memchr(s, 7, n - i), *esc = memchr(s, 27, n - i), *cut = (bel && (!esc || bel < esc)) ? bel : (esc ? esc : b + n); size_t k = (size_t)(cut - s); if (!ovf && k) { if (plen + k > 4194304) { plen = 0; ovf = 1; } else { if (plen + k > pcap) { u8 *np = realloc(pay, (plen + k) * 2); if (!np) { plen = 0; ovf = 1; } else { pay = np; pcap = (plen + k) * 2; } } if (!ovf) { memcpy(pay + plen, s, k); plen += k; } } } i = (size_t)(cut - b) + (cut < b + n); if (cut == bel) { osc_done(); st = 0; } else if (cut == esc) st = 4; }
    else { i++; if (c == '\\') { osc_done(); st = 0; } else { plen = ovf = 0; if (c == 27) st = 1; else { u8 t[2] = {27, c}; if (wall(fd, t, 2) < 0) return -1; st = 0; } } }
} return 0; }
int FN(close)(int fd) { if ((unsigned)fd < 1024) fdc[fd] = 0; return RC(fd); }
ssize_t FN(write)(int fd, const void *b, size_t n) { if (!n || !is_tty(fd)) return RW(fd, b, n); pthread_mutex_lock(&fmu); if (!st && clean(b, n)) { pthread_mutex_unlock(&fmu); return RW(fd, b, n); } int r = feed(fd, b, n); pthread_mutex_unlock(&fmu); return r < 0 ? -1 : (ssize_t)n; }
ssize_t FN(writev)(int fd, const struct iovec *v, int c) { if (c <= 0 || !is_tty(fd)) return RWV(fd, v, c); pthread_mutex_lock(&fmu); if (!st) { int ok = 1; for (int i = 0; i < c && ok; i++) if (v[i].iov_len && !clean(v[i].iov_base, v[i].iov_len)) ok = 0; if (ok) { pthread_mutex_unlock(&fmu); return RWV(fd, v, c); } } ssize_t tot = 0; for (int i = 0; i < c; i++) { if (v[i].iov_len && feed(fd, v[i].iov_base, v[i].iov_len) < 0) { pthread_mutex_unlock(&fmu); return -1; } tot += (ssize_t)v[i].iov_len; } pthread_mutex_unlock(&fmu); return tot; }
__attribute__((constructor)) static void hdr_init(void) { tty = isatty(1) || isatty(0); if (isatty(1)) fdc[1] = 2; }
__attribute__((destructor)) static void hdr_fini(void) { if (tty) { pthread_mutex_lock(&fmu); if (st == 1) wall(lfd, "\x1b", 1); else if (st == 2) { wall(lfd, "\x1b]", 2); if (hl) wall(lfd, "52;", hl); } st = 0; tty = 0; pthread_mutex_unlock(&fmu); } if (tpid == getpid()) { pthread_mutex_lock(&cmu); cstop = 1; pthread_cond_signal(&ccv); pthread_mutex_unlock(&cmu); pthread_join(cthr, NULL); if (cfails) fprintf(stderr, "hdr: 클립보드 복사 실패 %d회 (마지막 오류: %s)\n", cfails, clast); } }
#ifdef __APPLE__
__attribute__((used)) static const struct { const void *r, *o; } _iw __attribute__((section("__DATA,__interpose"))) = {(const void *)(unsigned long)&hdr_write, (const void *)(unsigned long)&write};
__attribute__((used)) static const struct { const void *r, *o; } _iwv __attribute__((section("__DATA,__interpose"))) = {(const void *)(unsigned long)&hdr_writev, (const void *)(unsigned long)&writev};
__attribute__((used)) static const struct { const void *r, *o; } _ic __attribute__((section("__DATA,__interpose"))) = {(const void *)(unsigned long)&hdr_close, (const void *)(unsigned long)&close};
#endif
