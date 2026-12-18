# Load with source in zsh. Keep the installed launcher for custom commands.
function hdr {
  emulate -L zsh
  local launch=$commands[hdr] target=$commands[rodeo] lib
  lib=$launch:h/../lib/libhdr.dylib
  if [[ -t 0 && ${1-} != -- && $launch == /* && $target == /* &&
        -x $launch && -x $target && ! -f $launch:h/libhdr.dylib &&
        -f $lib && -r $lib && $lib != *:* ]]; then
    DYLD_INSERT_LIBRARIES="$lib${DYLD_INSERT_LIBRARIES:+:$DYLD_INSERT_LIBRARIES}" command "$target" "$@"
  else
    command hdr "$@"
  fi
}
