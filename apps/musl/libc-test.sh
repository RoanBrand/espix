#!/usr/bin/env bash
#
# musl's own libc tests (libc-test), built with musl or with espix's libc, to run on a board.
#
#   apps/musl/libc-test.sh musl                     the S31 with musl
#   apps/musl/libc-test.sh picolibc [esp32s3]       espix's own libc, on either chip
#
# -> apps/musl/build-<target>/libc-test-<libc>/, a program a test and the runner. Not
# built are the tests that load a library, and those the libc has no function for, which
# are listed. README.md says how to run them.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
libc="${1:-musl}" target="${2:-esp32s31}"
url="https://repo.or.cz/libc-test.git"
pin="63e36e934e8f2bedf645303a90b64098e2af6c8f"
src="$here/third_party/libc-test"

case "$libc:$target" in
    musl:esp32s31)                      cc="$here/musl-cc" ;;
    picolibc:esp32s31|picolibc:esp32s3) cc="$root/tools/espix-cc --target=$target" ;;
    *) echo "usage: libc-test.sh musl | picolibc [esp32s31 | esp32s3]" >&2; exit 2 ;;
esac

if [ "$(git -C "$src" rev-parse HEAD 2>/dev/null || true)" != "$pin" ]; then
    rm -rf "$src"
    git clone -q "$url" "$src"
    git -C "$src" checkout -q "$pin"
fi

out="$here/build-$target/libc-test-$libc"
work="$out.work"
rm -rf "$out" "$work"
mkdir -p "$out" "$work"

# The options POSIX lets a system leave out: every one is on, so a missing one shows as a failure.
"$here/musl-cc" -E -xc - < "$src/src/common/options.h.in" 2>/dev/null |
    awk '/optiongroups_unistd_end/ {p = 1; next} p && !/^#/ && $2 != "" && $2 != "-1" {print "#define " $1 " " $2}' \
    > "$work/options.h"

export cc src out work
export flags="-std=c99 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -Os -w -I$work -I$src/src/common"
export strip="$root/tools/espix-cc --target=$target --strip"
for c in print rand path setrlim memfill vmfill utf8 fdfill; do
    $cc $flags -c "$src/src/common/$c.c" -o "$work/$c.o"
done
one()
{
    local n
    n=$(basename "$1" .c)
    if $cc $flags -fno-builtin -frounding-math "$1" "$work"/*.o -o "$work/$n" -lm 2> "$work/$n.log"; then
        $strip "$work/$n" "$out/$n"
    else
        echo "not built: $n: $(grep -aE 'error|undefined' "$work/$n.log" | head -1 | sed 's/.*error: //; s/.*undefined/undefined/' | cut -c1-90)"
    fi
}
export -f one
ls "$src"/src/functional/*.c "$src"/src/regression/*.c | grep -vE '_dso\.c|dlopen|tls_get_new' |
    xargs -P "$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)" -I{} bash -c 'one {}'
cp "$here/libc-test-run.sh" "$out/run.sh"
echo "libc-test: $(($(ls "$out" | wc -l) - 1)) tests in $out"
