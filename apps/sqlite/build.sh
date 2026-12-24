#!/usr/bin/env bash
#
# SQLite's shell for espix, built with tools/espix-cc: upstream's source, unchanged,
# as an ordinary POSIX app on either chip.
#
#   ./build.sh [esp32s31|esp32s3] [out]     tools/build-apps.sh calls it so
#
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
target="${1:-${ESPIX_TARGET:-$(head -n1 "$root/.espix/active" 2>/dev/null || echo esp32s31)}}"
build="$here/build-$target"
out="${2:-$build/sqlite.staged}"

"$here/fetch-sqlite.sh"
src=("$here"/third_party/sqlite-*/)
mkdir -p "$build"

# The shell has one thread and loads no extensions; sorting and temporary tables stay off the flash.
# No write-ahead log: its processes share an index through mmap(), where espix gives each a copy (README.md).
opts=(-DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_TEMP_STORE=2 -DSQLITE_DEFAULT_MEMSTATUS=0
      -DSQLITE_OMIT_WAL -DSQLITE_MAX_MMAP_SIZE=0 -DHAVE_USLEEP=1 -DHAVE_LOCALTIME_R=1 -DHAVE_GMTIME_R=1)
case "$target" in
    esp32s31|esp32s3) ;;
    *) echo "sqlite: no target $target (esp32s31, esp32s3)" >&2; exit 1 ;;
esac

cc=("$root/tools/espix-cc" --target="$target" -Os -I"${src[0]}" "${opts[@]}")
"${cc[@]}" -c -o "$build/sqlite3.o" "${src[0]}sqlite3.c" & lib=$!
"${cc[@]}" -c -o "$build/shell.o" "${src[0]}shell.c"
wait "$lib"
"${cc[@]}" -o "$build/sqlite" "$build/shell.o" "$build/sqlite3.o" -lm
"$root/tools/espix-cc" --target="$target" --strip "$build/sqlite" "$out"
