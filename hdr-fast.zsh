# Load with source in zsh. Avoids spawning a subshell for hdr and hdr -- <cmd>.
function hdr {
  emulate -L zsh
  local launch=$commands[hdr] target lib
  local -a args
  if [[ ${1-} == -- ]]; then
    if (( $# >= 2 )); then
      if [[ $2 == */* ]]; then
        target=$2
      else
        target=$commands[$2]
      fi
      (( $# > 2 )) && args=("${@[3,-1]}")
    fi
  else
    target=$commands[rodeo]
    args=("$@")
  fi
  if [[ -t 0 && $launch == /* && -x $launch &&
        -n $target && -f $target && -x $target ]]; then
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
      [[ $target == -* ]] && target=./$target
      DYLD_INSERT_LIBRARIES=$libs command -- "$target" "${args[@]}"
      return
    fi
  fi
  command hdr "$@"
}
