#!/usr/bin/env bash
#
# BusyBox for espix, built with tools/espix-cc: an ordinary POSIX app on either
# chip. On the S31 `sh` is ash and hush is there too; the S3 has no fork, so
# its `sh` is hush, the one BusyBox shell built for that.
#
#   ./build.sh [esp32s31|esp32s3] [out]     tools/build-apps.sh calls it so
#
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
target="${1:-${ESPIX_TARGET:-$(head -n1 "$root/.espix/active" 2>/dev/null || echo esp32s31)}}"
build="$here/build-$target"
out="${2:-$build/busybox.staged}"
jobs="${ESPIX_BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"
make=$(command -v gmake || command -v make)

case "$target" in
    esp32s31|esp32s3) ;;
    *) echo "busybox: no target $target (esp32s31, esp32s3)" >&2; exit 1 ;;
esac

"$here/fetch-busybox.sh"
src="$here/third_party/busybox"
obj="$build/obj"
mkdir -p "$obj"

# allnoconfig, then this: the shells, line editing, and the tools a script and the shells' own tests reach for.
frag="$build/config.frag"
cat "$here/config.common" > "$frag"
cat "$here/config.$target" >> "$frag"

cc="$root/tools/espix-cc --target=$target -include $here/espix-compat.h"
ar=$("$root/tools/espix-cc" --target="$target" --tool=ar)
strip=$("$root/tools/espix-cc" --target="$target" --tool=strip)
# Kbuild's partial links are ld -r through the chip's own gcc (the bare Xtensa ld has no S3 config), not espix-cc.
case "$target" in
    esp32s31) gcc_name=riscv32-esp-elf-gcc ;;
    esp32s3)  gcc_name=xtensa-esp32s3-elf-gcc ;;
esac
ld="$(dirname "$ar")/$gcc_name -nostdlib"
mk=("$make" -C "$src" O="$obj" CROSS_COMPILE= ARCH=espix HOSTCC=cc CC="$cc" LD="$ld" AR="$ar" STRIP="$strip")

# allnoconfig drops most of a KCONFIG_ALLCONFIG fragment, so it goes into the .config and oldconfig settles it.
if [ ! -f "$obj/.config" ] || [ "$here/config.common" -nt "$obj/.config" ] ||
   [ "$here/config.$target" -nt "$obj/.config" ] || [ "$0" -nt "$obj/.config" ]; then
    "${mk[@]}" allnoconfig > "$build/config.log" 2>&1
    python3 - "$obj/.config" "$frag" <<'PY'
import re, sys
conf, frag = sys.argv[1], sys.argv[2]
want = dict(l.strip().split("=", 1) for l in open(frag) if l.strip() and not l.startswith("#"))
keep = [l for l in open(conf) if not re.match(r"(# )?(CONFIG_\w+)( is not set|=)", l)
        or re.match(r"(# )?(CONFIG_\w+)", l).group(2) not in want]
open(conf, "w").write("".join(keep) + "".join(f"{k}={v}\n" for k, v in want.items()))
PY
    yes '' | "${mk[@]}" oldconfig >> "$build/config.log" 2>&1 || true
    lost=$(grep -vxFf "$obj/.config" "$frag" || true)
    [ -z "$lost" ] || { echo "busybox: the config dropped:" >&2; echo "$lost" >&2; exit 1; }
fi
"${mk[@]}" -j"$jobs" busybox > "$build/make.log" 2>&1 || { tail -40 "$build/make.log" >&2; exit 1; }

"$root/tools/espix-cc" --target="$target" --strip "$obj/busybox_unstripped" "$out"
echo "busybox: $out ($(wc -c < "$out" | tr -d ' ') bytes)"
