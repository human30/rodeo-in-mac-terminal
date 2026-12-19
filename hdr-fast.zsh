# Load with source in zsh. Keep the installed launcher for custom commands.
function hdr {
  emulate -L zsh
  local launch=$commands[hdr] target=$commands[rodeo] lib
  if [[ -t 0 && ${1-} != -- && $launch == /* && $target == /* &&
        -x $launch && -x $target ]]; then
    local base=$launch:h
    if [[ -f $base/libhdr.dylib && -r $base/libhdr.dylib ]]; then
      lib=$base/libhdr.dylib
    elif [[ -f $base/../lib/libhdr.dylib && -r $base/../lib/libhdr.dylib ]]; then
      lib=$base/../lib/libhdr.dylib
    elif [[ -L $launch ]]; then
      base=${launch:A:h}
      if [[ -f $base/libhdr.dylib && -r $base/libhdr.dylib ]]; then
        lib=$base/libhdr.dylib
      elif [[ -f $base/../lib/libhdr.dylib && -r $base/../lib/libhdr.dylib ]]; then
        lib=$base/../lib/libhdr.dylib
      fi
    fi
    if [[ -n $lib && $lib != *:* ]]; then
      local libs=${DYLD_INSERT_LIBRARIES-}
      if [[ ":$libs:" != *":$lib:"* ]]; then
        libs="$lib${libs:+:$libs}"
      fi
      DYLD_INSERT_LIBRARIES=$libs command "$target" "$@"
      return
    fi
  fi
  command hdr "$@"
}
