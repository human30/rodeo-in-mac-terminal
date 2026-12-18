// Use the real GCD worker and macOS Pasteboard APIs with a private board.
#include <ApplicationServices/ApplicationServices.h>
#include <assert.h>
#include <util.h>

#define HDR_PRIVATE_BOARD
#include "../libhdr.c"

static void expect_text(const char *text, size_t repeats) {
  assert(api.ready && board && !pending.size);
  // Keep the verifier itself free of eager framework links. The first real
  // copy must have loaded both frameworks before we try to read the result.
  void *app = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices",
                     RTLD_NOLOAD | RTLD_LAZY);
  void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",
                    RTLD_NOLOAD | RTLD_LAZY);
  assert(cf && app);
  __typeof__(&PasteboardGetItemIdentifier) identifier = dlsym(app, "PasteboardGetItemIdentifier");
  __typeof__(&PasteboardCopyItemFlavorData) read_item = dlsym(app, "PasteboardCopyItemFlavorData");
  __typeof__(&CFDataGetLength) length = dlsym(cf, "CFDataGetLength");
  __typeof__(&CFDataGetBytePtr) bytes = dlsym(cf, "CFDataGetBytePtr");
  assert(identifier && read_item && length && bytes);
  api.sync(board);
  PasteboardItemID item;
  CFDataRef data;
  assert(!identifier(board, 1, &item));
  assert(!read_item(board, item, api.text, &data));
  size_t len = strlen(text);
  assert(length(data) == (CFIndex)(len * repeats));
  for (size_t i = 0; i < repeats; i++)
    assert(!memcmp(bytes(data) + i * len, text, len));
  api.release(data);
  dlclose(cf);
  dlclose(app);
}

int main(void) {
  alarm(15);
  int master, slave;
  assert(!openpty(&master, &slave, NULL, NULL, NULL));
  const char query[] = "\033]52;c;?\007";
  assert(hdr_write(slave, query, sizeof query-1) == sizeof query-1);
  assert(!api.ready && !pbq);
  const char first[] = "\033]52;c;YWJj\007";
  for (int i = 0; i < 100; i++)
    assert(hdr_write(slave, first, sizeof first-1) == sizeof first-1);
  // The original buffer need not outlive write, even for a no-copy CFData.
  char large[8192];
  for (size_t i = 0; i < sizeof large; i += 8) memcpy(large + i, "7JWI64WV", 8);
  struct iovec parts[] = {{"\033]52;c;", 7}, {large, sizeof large}, {"\007", 1}};
  dispatch_suspend(pbq);
  assert(hdr_writev(slave, parts, 3) == sizeof large+8);
  memset(large, 0, sizeof large);
  dispatch_resume(pbq);
  dispatch_sync_f(pbq, NULL, barrier);
  expect_text("안녕", 1024);
  struct iovec last[] = {{"\033]52;c;7JWI", 11}, {"64WV\033\\", 6}};
  assert(hdr_writev(slave, last, 2) == 17);
  hdr_fini(); // The last copy must finish before shutdown returns.
  expect_text("안녕", 1);
  api.release(board);
  close(master);
  close(slave);
  puts("Private macOS Pasteboard and asynchronous UTF-8 copy passed");
}
