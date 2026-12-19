#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
sh -n hdr
mkdir "$d/bin" "$d/lib"
cp hdr "$d/bin/"
# Compile the target for the same architecture as libhdr. System printf and
# /bin/sh may use arm64e or discard DYLD_* depending on the macOS host.
cc -Wall -Wextra -Werror -x c -o "$d/bin/rodeo" - <<'EOF'
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
  const char *libs = getenv("DYLD_INSERT_LIBRARIES");
  if (!libs) return 1;
  for (int i = 1; i < argc; i++) printf("<%s>", argv[i]);
  fputs(libs, stdout);
  return 0;
}
EOF
if [ "$(uname -s)" = Darwin ]; then
  # Exercise a clean install, leaving the user's build directory alone.
  mkdir "$d/src"
  cp Makefile hdr hdr-fast.zsh libhdr.c "$d/src/"
  # Exercise the ordinary-copy fallback, then upgrade it in place. The
  # compressed file must still be the exact signed Mach-O produced by clang.
  make -s -C "$d/src" install PREFIX="$d" DITTO=false CC="cc -Wall -Wextra -Werror"
  cmp "$d/src/build/libhdr.dylib" "$d/lib/libhdr.dylib"
  # A copy command that reports success without writing the file must not
  # destroy the previously working installation.
  if make -s -C "$d/src" install PREFIX="$d" DITTO=true >"$d/short-copy.log" 2>&1; then
    echo "Accepted a truncated library" >&2
    exit 1
  fi
  cmp "$d/src/build/libhdr.dylib" "$d/lib/libhdr.dylib"
  make -s -C "$d/src" install PREFIX="$d"
  cmp "$d/src/build/libhdr.dylib" "$d/lib/libhdr.dylib"
  cmp "$d/src/build/hdr" "$d/bin/hdr"
  cmp "$d/src/hdr-fast.zsh" "$d/share/hdr/hdr-fast.zsh"
  make -s -C "$d/src" clean
  test ! -e "$d/src/build"
  if [ "$(uname -m)" = arm64 ]; then codesign --verify --strict "$d/lib/libhdr.dylib"; fi
  mv "$d/lib/libhdr.dylib" "$d/libhdr.dylib"
  if otool -L "$d/libhdr.dylib" | grep -Eq '(ApplicationServices|CoreFoundation)\.framework/'; then
    echo "Clipboard frameworks should only load on the first copy" >&2
    exit 1
  fi
  cc -O2 -Wall -Wextra -Werror tests/probe.c -o "$d/probe"
  cc -O2 -Wall -Wextra -Werror "$@" tests/pasteboard.c -o "$d/pasteboard" -lutil
  "$d/pasteboard"
else
  # Linux checks path selection only. There is no dyld loader.
  touch "$d/libhdr.dylib"
fi
cc -std=gnu11 -O2 -Wall -Wextra -Werror "$@" tests/test.c -pthread -lutil -o "$d/test"
"$d/test"
python3 - "$d" <<'PY'
import errno, os, pathlib, pty, select, subprocess, sys
root = pathlib.Path(sys.argv[1]).resolve()
hdr = root / "bin/hdr"
zsh_helper = pathlib.Path("hdr-fast.zsh").resolve()
if sys.platform == "darwin":
    expected = b"#!/bin/dash" if os.access("/bin/dash", os.X_OK) else b"#!/bin/sh"
    assert hdr.read_bytes().splitlines()[0] == expected
master, slave = pty.openpty()
def check(args, code, output, stdin=slave):
    p = subprocess.run([hdr, *args], stdin=stdin, capture_output=True, text=True, timeout=5)
    if p.returncode != code or output not in (p.stderr if code else p.stdout):
        raise SystemExit(f"{args} returned {p.returncode}, {p.stdout!r}, {p.stderr!r}")

def probe():
    # Darwin can wait for a controlling terminal to drain during process exit.
    # Read as the child runs and close the master before waiting for it.
    reader, writer = pty.openpty()
    proc = subprocess.Popen([hdr, "--", root / "probe"], stdin=writer, stdout=writer,
                            stderr=writer, start_new_session=True)
    os.close(writer)
    result = bytearray()
    try:
        while select.select([reader], [], [], 5)[0]:
            try:
                chunk = os.read(reader, 1024)
            except OSError as e:
                if e.errno != errno.EIO:
                    raise
                break
            if not chunk:
                break
            result.extend(chunk)
    finally:
        os.close(reader)
    if proc.wait(timeout=5) or result != b"ABCDE\033]FG\033]52;c;?\007H\033]5":
        raise SystemExit(f"native OSC 52 filtering failed: {proc.returncode}, {result!r}")

check([], 2, "TTY required", subprocess.DEVNULL)
check(["--"], 2, "usage:")
check(["--", "hdr-nonexistent-command"], 127, "not found")
check(["--", "--"], 127, "not found")
check(["--", "-v"], 127, "not found")
check(["--", "echo", "test"], 1, "libhdr.dylib")
os.environ["PATH"] = str(hdr.parent) + os.pathsep + os.environ["PATH"]
rodeo = hdr.with_name("rodeo")
source = root / "libhdr.dylib"
for base in (root / "lib", root / "bin"):
    lib = base / "libhdr.dylib"
    source.rename(lib)
    source = lib
    path = hdr.parent / "../lib/libhdr.dylib" if base.name == "lib" else lib
    check(["--", rodeo, "one two", "three"], 0, "<one two><three>" + str(path))
    check(["one two"], 0, "<one two>" + str(path))
    if sys.platform == "darwin":
        probe()
        # Run two commands in the same shell. A function must never exec
        # over its caller or leave injection enabled for a later command.
        alias = root / "alias.dylib"
        alias.unlink(missing_ok=True)
        alias.symlink_to(lib)
        script = '''
            source "$1" || exit 1
            hdr "" "one two" || exit 2
            [[ -z $DYLD_INSERT_LIBRARIES ]] || exit 3
            DYLD_INSERT_LIBRARIES="$3" hdr dedup || exit 4
            DYLD_INSERT_LIBRARIES="$4" hdr prepend || exit 5
            hdr -- "$2" || exit 6
            hdr -- "$2" "" "안녕" || exit 7
            hdr -- rodeo from-path || exit 8
            [[ -z $DYLD_INSERT_LIBRARIES ]] || exit 9
            (hdr -- 2>/dev/null); [[ $? -eq 2 ]] || exit 10
            (hdr -- hdr-nonexistent-command 2>/dev/null); [[ $? -eq 127 ]] || exit 11
        '''
        run = subprocess.run(["/bin/zsh", "-fc", script, "zsh", zsh_helper, rodeo, str(path), str(alias)],
                             stdin=slave, capture_output=True, text=True, timeout=5, check=True)
        assert run.stdout == (f"<><one two>{path}<dedup>{path}"
                              f"<prepend>{path}:{alias}{path}"
                              f"<><안녕>{path}<from-path>{path}"), run.stdout
    else:
        # On macOS runners with SIP disabled, pre-setting DYLD_INSERT_LIBRARIES
        # with an arm64 dylib aborts the arm64e /bin/dash interpreter itself.
        env = dict(os.environ, DYLD_INSERT_LIBRARIES=str(path))
        dedup = subprocess.run([hdr, "again"], stdin=slave, env=env, capture_output=True,
                               text=True, timeout=5, check=True)
        assert dedup.stdout == f"<again>{path}", dedup.stdout
        env = dict(os.environ, DYLD_INSERT_LIBRARIES="/other.dylib")
        prepend = subprocess.run([hdr, "plus"], stdin=slave, env=env, capture_output=True,
                                 text=True, timeout=5, check=True)
        assert prepend.stdout == f"<plus>{path}:/other.dylib", prepend.stdout
link = root / "custom path" / "hdr"
link.parent.mkdir()
link.symlink_to("../bin/hdr")
hdr = link
check(["--", rodeo, "", "two words", "-v"], 0, "<><two words><-v>" + str(path))
if sys.platform == "darwin":
    probe()
    # Symlinked hdr in PATH should also resolve libhdr.dylib in hdr-fast.zsh.
    link_env = dict(os.environ, PATH=f"{link.parent}{os.pathsep}{os.environ['PATH']}")
    run = subprocess.run(["/bin/zsh", "-fc", 'source "$1" && hdr via-link', "zsh", zsh_helper],
                         stdin=slave, env=link_env, capture_output=True, text=True,
                         timeout=5, check=True)
    assert run.stdout == f"<via-link>{source}", run.stdout
os.chdir(root)
hdr = pathlib.Path("bin/hdr")
check(["relative"], 0, "<relative>" + str(path))
dash = root / "bin/-local-command"
dash.symlink_to("rodeo")
check(["--", "-local-command", "args"], 0, "<args>" + str(path))
if sys.platform == "darwin":
    # Check the portable launcher alongside the optimized install.
    hdr = root / "src/hdr"
    hdr.with_name("libhdr.dylib").symlink_to(source)
    check(["fallback", ""], 0, "<fallback><>" + str(hdr.with_name("libhdr.dylib")))
    probe()
hdr = root / "missing:separator" / "hdr"
hdr.parent.mkdir()
hdr.write_bytes(link.read_bytes())
hdr.chmod(0o755)
hdr.with_name("libhdr.dylib").touch()
check(["--", rodeo, "test"], 1, "cannot contain")
print("hdr launcher checks passed")
PY
