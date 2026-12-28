#!/usr/bin/env bash
#
# MicroPython's Unix port for espix, built with tools/espix-cc: an ordinary POSIX app
# on either chip. What is different from upstream's own build is in variant/.
#
#   ./build.sh [esp32s31|esp32s3] [out]     tools/build-apps.sh calls it so
#
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
target="${1:-${ESPIX_TARGET:-$(head -n1 "$root/.espix/active" 2>/dev/null || echo esp32s31)}}"
build="$here/build-$target"
out="${2:-$build/micropython.staged}"
jobs="${ESPIX_BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"
make=$(command -v gmake || command -v make)

case "$target" in
    esp32s31|esp32s3) ;;
    *) echo "micropython: no target $target (esp32s31, esp32s3)" >&2; exit 1 ;;
esac

"$here/fetch-micropython.sh"
src="$here/third_party/micropython"
mkdir -p "$build"
# make does not see a change of the compiler wrapper.
if [ -d "$build/obj" ] && [ "$root/tools/espix-cc" -nt "$build/obj" ]; then
    rm -rf "$build/obj"
fi

# mpy-cross runs here, on the host: it compiles the Python modules that are built in.
"$make" -C "$src/mpy-cross" -j"$jobs" > "$build/mpy-cross.log" 2>&1 || { tail -30 "$build/mpy-cross.log" >&2; exit 1; }

# UNAME_S: the Makefile asks the host's name, and would take a Mac's compiler flags. The version is
# the sources', where upstream would ask git, and hear of espix.
version=$(sed 's#.*/##' "$src/.espix-version")
MICROPY_GIT_TAG="$version" MICROPY_GIT_HASH="$version" \
    "$make" -C "$src/ports/unix" -j"$jobs" ESPIX_TARGET="$target" UNAME_S=Linux VARIANT=espix VARIANT_DIR="$here/variant" BUILD="$build/obj" \
    MPY_LIB_DIR="$here/third_party/micropython-lib" CROSS_COMPILE= CC="$root/tools/espix-cc --target=$target" STRIP= SIZE=true LIBPTHREAD= \
    > "$build/make.log" 2>&1 || { tail -40 "$build/make.log" >&2; exit 1; }

"$root/tools/espix-cc" --target="$target" --strip "$build/obj/micropython" "$out"
echo "micropython: $out ($(wc -c < "$out" | tr -d ' ') bytes)"
