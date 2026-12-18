#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
sh -n hdr
mkdir "$d/bin" "$d/lib"
cp hdr "$d/bin/"
if [ "$(uname -s)" = Darwin ]; then
  cc -O3 -dynamiclib -o "$d/libhdr.dylib" libhdr.c -framework ApplicationServices -framework CoreFoundation
  # A local executable avoids SIP. A query exercises dyld without changing the clipboard.
  cc -x c -o "$d/probe" - <<'EOF'
#include <unistd.h>
int main(void) {
  const char s[] = "A\033]52;c;?\007B";
  return write(1, s, sizeof s - 1) != sizeof s - 1;
}
EOF
else
  # Linux checks path selection only. There is no dyld loader.
  touch "$d/libhdr.dylib"
fi
cc -std=gnu11 -O2 -Wall -Wextra -Werror "$@" tests/test.c -pthread -lutil -o "$d/test"
"$d/test"
python3 - "$d" <<'PY'
import os, pathlib, pty, select, subprocess, sys
root = pathlib.Path(sys.argv[1]).resolve()
hdr = root / "bin/hdr"
master, slave = pty.openpty()
def check(args, code, output, stdin=slave):
    p = subprocess.run([hdr, *args], stdin=stdin, capture_output=True, text=True, timeout=5)
    if p.returncode != code or output not in (p.stderr if code else p.stdout):
        raise SystemExit(f"{args} returned {p.returncode}, {p.stdout!r}, {p.stderr!r}")

check([], 2, "TTY required", subprocess.DEVNULL)
check(["--"], 2, "usage:")
check(["--", "hdr-nonexistent-command"], 127, "not found")
check(["--", "echo", "test"], 1, "libhdr.dylib")
os.environ["PATH"] = str(hdr.parent) + os.pathsep + os.environ["PATH"]
rodeo = hdr.with_name("rodeo")
rodeo.write_text('#!/bin/sh\nprintf "<%s>" "$@"\nprintf "%s" "$DYLD_INSERT_LIBRARIES"\n')
rodeo.chmod(0o755)
source = root / "libhdr.dylib"
for base in (root / "lib", root / "bin"):
    lib = base / "libhdr.dylib"
    source.rename(lib)
    source = lib
    check(["--", "printf", "<%s>", "one two", "three"], 0, "<one two><three>")
    # SIP may strip DYLD_* when starting /bin/sh on macOS.
    path = hdr.parent / "../lib/libhdr.dylib" if base.name == "lib" else lib
    check(["one two"], 0, "<one two>" + (str(path) if sys.platform != "darwin" else ""))
    if sys.platform == "darwin":
        subprocess.run([hdr, "--", root / "probe"], stdin=slave, stdout=slave, check=True, timeout=5)
        if not select.select([master], [], [], 2)[0] or os.read(master, 128) != b"AB":
            raise SystemExit("native OSC 52 filtering failed")
print("hdr launcher checks passed")
PY
