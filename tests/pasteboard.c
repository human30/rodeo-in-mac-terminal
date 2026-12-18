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

int main(void) {
  alarm(15);
  int master, slave;
  assert(!openpty(&master, &slave, NULL, NULL, NULL));
  const char first[] = "\033]52;c;YWJj\007";
  for (int i = 0; i < 100; i++)
    assert(hdr_write(slave, first, sizeof first-1) == sizeof first-1);
  struct iovec last[] = {{"\033]52;c;7JWI", 11}, {"64WV\033\\", 6}};
  assert(hdr_writev(slave, last, 2) == 17);
  hdr_fini(); // The last copy must finish before shutdown returns.
  assert(board && !pending);
  PasteboardSynchronize(board);
  PasteboardItemID item;
  CFDataRef data;
  assert(!PasteboardGetItemIdentifier(board, 1, &item));
  assert(!PasteboardCopyItemFlavorData(board, item, CFSTR("public.utf8-plain-text"), &data));
  const char expected[] = "안녕";
  assert(CFDataGetLength(data) == sizeof expected-1);
  assert(!memcmp(CFDataGetBytePtr(data), expected, sizeof expected-1));
  CFRelease(data);
  CFRelease(board);
  close(master);
  close(slave);
  puts("Private macOS Pasteboard and asynchronous UTF-8 copy passed");
}
