// Run through the actual launcher and dyld. Only queries, no clipboard writes.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

extern ssize_t write_nc(int, const void *, size_t) __asm__("_write$NOCANCEL");
extern ssize_t writev_nc(int, const struct iovec *, int) __asm__("_writev$NOCANCEL");
extern int close_nc(int) __asm__("_close$NOCANCEL");

#define SEND(fn, fd, text) assert(fn(fd, text, sizeof(text)-1) == sizeof(text)-1)

int main(void) {
  assert(!ioctl(0, TIOCSCTTY, 0));
  int tty = open("/dev/tty", O_WRONLY);
  assert(tty >= 0);
  SEND(write, 1, "A\033]5");
  struct iovec v[] = {{"2;c;", 4}, {"?\007B", 3}};
  assert(writev(2, v, 2) == 7);
  SEND(write_nc, tty, "C\033]52;");
  struct iovec w[] = {{"c;?\033", 4}, {"\\D", 2}};
  assert(writev_nc(1, w, 2) == 6);
  int alias = dup(1);
  assert(alias >= 0);
  SEND(write, alias, "E\033]");
  assert(!close_nc(alias));
  SEND(write, 1, "F\033]5");
  assert(dup2(-1, 1) == -1 && errno == EBADF);
  SEND(write, 1, "2;c;?\007G");

  // A post-fork child cannot use the parent's locks or pending parser.
  pid_t pid = fork();
  assert(pid >= 0);
  if (!pid) {
    SEND(write, 1, "\033]52;c;?\007");
    _exit(0);
  }
  int status;
  assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
  SEND(write, tty, "H\033]5");
  return 0; // Destructor flushes the held prefix.
}
