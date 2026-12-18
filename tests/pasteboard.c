// Use the real GCD worker and macOS Pasteboard APIs with a private board.
#include <ApplicationServices/ApplicationServices.h>
#include <assert.h>
#include <util.h>

static PasteboardRef board;
static OSStatus private_board(PasteboardRef *out) {
  OSStatus status = PasteboardCreate(kPasteboardUniqueName, out);
  if (status == noErr) {
    if (board) CFRelease(board);
    board = (PasteboardRef)CFRetain(*out);
  }
  return status;
}
#define PasteboardCreate(name, out) private_board(out)
#include "../libhdr.c"

static void expect_text(const char *text, size_t repeats) {
  assert(board && !pending);
  PasteboardSynchronize(board);
  PasteboardItemID item;
  CFDataRef data;
  assert(!PasteboardGetItemIdentifier(board, 1, &item));
  assert(!PasteboardCopyItemFlavorData(board, item, CFSTR("public.utf8-plain-text"), &data));
  size_t len = strlen(text);
  assert(CFDataGetLength(data) == (CFIndex)(len * repeats));
  for (size_t i = 0; i < repeats; i++)
    assert(!memcmp(CFDataGetBytePtr(data) + i * len, text, len));
  CFRelease(data);
}

int main(void) {
  alarm(15);
  int master, slave;
  assert(!openpty(&master, &slave, NULL, NULL, NULL));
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
  CFRelease(board);
  close(master);
  close(slave);
  puts("Private macOS Pasteboard and asynchronous UTF-8 copy passed");
}
