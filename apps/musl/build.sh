#!/usr/bin/env bash
#
# musl for the S31, a static libc for musl-cc, and apps/hello built on it.
#
#   ./build.sh [esp32s31] [out]     tools/build-apps.sh calls it so
#
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
target="${1:-esp32s31}"
[ "$target" = esp32s31 ] || { echo "musl: the S31 only; musl has no Xtensa port" >&2; exit 1; }
build="$here/build-$target"
out="${2:-$build/musl.staged}"
inst="$build/inst"
jobs="${ESPIX_BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"
make=$(command -v gmake || command -v make)

"$here/fetch-musl.sh"
src="$here/third_party/musl"
gcc=$("$root/tools/espix-cc" --tool=gcc)
tool="${gcc%gcc}"

if [ ! -f "$inst/lib/libc.a" ] || [ "$src/.espix-version" -nt "$inst/lib/libc.a" ] || [ "$0" -nt "$inst/lib/libc.a" ]; then
    rm -rf "$build/obj" "$inst"
    mkdir -p "$build/obj"
    # Zaamo is left out: a U-mode AMO is not atomic across the S31's cores, and musl then uses LR/SC.
    (cd "$build/obj" && CC="$gcc -march=rv32imafc_zicsr_zifencei_zalrsc_zcb_zcmp_zcmt -mabi=ilp32f -mno-cm-popret" \
        AR="${tool}ar" RANLIB="${tool}ranlib" CROSS_COMPILE="$tool" CFLAGS="-Os -ffunction-sections -fdata-sections" \
        "$src/configure" --target=riscv32-linux-musl --prefix="$inst" --disable-shared) > "$build/config.log" 2>&1
    "$make" -C "$build/obj" -j"$jobs" install > "$build/make.log" 2>&1 || { tail -40 "$build/make.log" >&2; exit 1; }
fi

# What tells the kernel which ABI the program was built for: no shared libc, so no build id.
abi=$(sed -n 's/^#define ESPIX_ABI_VERSION \([0-9]*\).*/\1/p' "$root/components/espix_proc/include/espix_syscall.h")
cat > "$build/abi-note.S" <<NOTE
.section .note.espix,"a",@note
.balign 4
.4byte 6, 24, 1
.asciz "espix"
.balign 4
.4byte $abi
.zero 20
NOTE
"$gcc" -march=rv32imafc_zicsr -mabi=ilp32f -c "$build/abi-note.S" -o "$inst/lib/abi-note.o"

"$here/musl-cc" -Os -o "$build/hello" "$root/apps/hello/main/hello.c"
"$root/tools/espix-cc" --strip "$build/hello" "$out"
echo "musl: $out ($(wc -c < "$out" | tr -d ' ') bytes), and apps/musl/musl-cc to build others"
