#!/usr/bin/env bash
#
# SDL_net as a shared library, beside SDL2 and SDL_mixer and for the same
# reason: one copy for every app that links it (tools/fetch-sdl2net.py). It is
# a thin wrapper over the socket API -- no codecs, no other dependencies.
#
#   tools/build-sdl2net-so.sh [esp32s31] [--update-exports]
#
# -> build-sdl2net-<target>/libSDL2_net.so          what apps link against
#    build-sdl2net-<target>/libSDL2_net.so.staged   what build-apps.sh stages as /lib/libSDL2_net.so.<major>
#
# Its exports are checked against user/sdl2net/libSDL2_net.exports.<target>,
# and its undefined names against libc.so and libSDL2.so.
#
set -euo pipefail
export LC_ALL=C

root=$(cd "$(dirname "$0")/.." && pwd)
update_exports=no
args=()
for a in "$@"; do
    case "$a" in
        --update-exports) update_exports=yes ;;
        *)                args+=("$a") ;;
    esac
done
target=${args[0]:-$(head -n1 "$root/.espix/active" 2>/dev/null || echo esp32s31)}
case "$target" in
    esp32s31) triple=riscv32-esp-elf; gname=riscv32-esp-elf-gcc; tool=riscv32-esp-elf-
              arch=(-march=rv32imafc_zicsr_zifencei_zaamo_zalrsc_zcb_zcmp_zcmt -mabi=ilp32f -mno-cm-popret)
              cflags=(-fPIC -ftls-model=initial-exec -fvisibility=hidden) ;;
    *) echo "build-sdl2net-so: no target $target (esp32s31)" >&2; exit 1 ;;
esac

net="$root/external/sdl2net"
[[ -f "$net/SDL_net.h" ]] || { echo "build-sdl2net-so: no SDL_net at $net; tools/fetch-sdl2net.py fetches it" >&2; exit 1; }
gcc=$(command -v "$gname" || ls -d "$HOME"/.espressif/tools/"$triple"/*/"$triple"/bin/"$gname" 2>/dev/null | tail -1)
[[ -x "$gcc" ]] || { echo "build-sdl2net-so: no $gname" >&2; exit 1; }
bin=$(dirname "$gcc")
version_h="$net/SDL_net.h"
major=$(sed -n 's/^#define SDL_NET_MAJOR_VERSION *\([0-9]*\).*/\1/p' "$version_h" 2>/dev/null)
[[ -n $major ]] || { echo "build-sdl2net-so: no SDL_NET_MAJOR_VERSION in $version_h" >&2; exit 1; }
conf="$root/user/sdl2net"
exports="$conf/libSDL2_net.exports.$target"
out="$root/build-sdl2net-$target"
split="$root/build-libc-$target/split"

"$root/tools/build-sdl2-so.sh" "$target" >/dev/null
sdlout="$root/build-sdl2-$target"

deps=("$0" "$version_h" "$split/libc.so" "$sdlout/libSDL2.so")
if [[ $update_exports == no && -f "$out/libSDL2_net.so" &&
      -z "$(find "${deps[@]}" -newer "$out/libSDL2_net.so" 2>/dev/null | head -1)" &&
      -z "$(find "$net" -name '*.c' -newer "$out/libSDL2_net.so" 2>/dev/null | head -1)" ]]; then
    echo "build-sdl2net-so: $target is up to date (SDL_net $major)"
    exit 0
fi

mkdir -p "$out"
lock="$out.lock"
for _ in $(seq 1 600); do
    mkdir "$lock" 2>/dev/null && break
    sleep 1
done
[[ -d "$lock" ]] || { echo "build-sdl2net-so: $lock is held; remove it if no build is running" >&2; exit 1; }
trap 'rmdir "$lock" 2>/dev/null' EXIT

echo "build-sdl2net-so: building SDL_net $major for $target"
obj="$out/obj"
rm -rf "$obj"
mkdir -p "$obj"

srcs=("$net"/SDLnet.c "$net"/SDLnetselect.c "$net"/SDLnetTCP.c "$net"/SDLnetUDP.c)
export ESPIX_SDLNET_CC="$root/tools/espix-cc" ESPIX_SDLNET_TARGET="$target" ESPIX_SDLNET_OBJ="$obj"
export ESPIX_SDLNET_FLAGS="${cflags[*]}"
export ESPIX_SDLNET_INCS="-I$net -I$root/external/sdl2/include -I$root/user/sdl2"
export ESPIX_SDLNET_NET="$net"
printf '%s\n' "${srcs[@]}" | xargs -P "$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)" -n 1 sh -c '
    f="$1"
    o="$ESPIX_SDLNET_OBJ/$(printf %s "$f" | sed "s|^$ESPIX_SDLNET_NET/||; s|/|_|g; s|\.c$|.o|")"
    $ESPIX_SDLNET_CC --target="$ESPIX_SDLNET_TARGET" -c $ESPIX_SDLNET_FLAGS -O2 -Wall $ESPIX_SDLNET_INCS \
        -D__ESPIX__=1 "$f" -o "$o" 2> "$o.err" || { echo "build-sdl2net-so: $f does not compile" >&2; exit 255; }
' sh

rtlibs=("$split/libgcc-pic.a")
[[ -f "$split/librt-pic.a" ]] && rtlibs+=("$split/librt-pic.a")
if ! "$gcc" "${arch[@]}" -shared -nostdlib -Wl,-soname="libSDL2_net.so.$major" -Wl,--build-id=sha1 -Wl,-z,now \
        -Wl,--hash-style=gnu -Wl,-z,noexecstack -Wl,--gc-sections -Wl,-Bsymbolic-functions \
        "$obj"/*.o -L"$split" -lc -L"$sdlout" -lSDL2 \
        -Wl,--start-group "${rtlibs[@]}" -Wl,--end-group -Wl,--exclude-libs,libgcc-pic.a:librt-pic.a \
        -o "$out/libSDL2_net.so.tmp" > "$out/link.log" 2>&1; then
    cat "$out/link.log" >&2
    exit 1
fi
if "$bin/${tool}readelf" -d "$out/libSDL2_net.so.tmp" | grep -q TEXTREL; then
    echo "build-sdl2net-so: libSDL2_net.so has text relocations" >&2
    exit 1
fi
known=$("$bin/${tool}nm" -D --defined-only "$split/libc.so" "$sdlout/libSDL2.so" | awk '{print $NF}' | sort -u)
missing=$(comm -23 <("$bin/${tool}nm" -D --undefined-only "$out/libSDL2_net.so.tmp" | awk '$1 == "U" {print $2}' | sort -u) <(printf '%s\n' "$known"))
if [[ -n $missing ]]; then
    echo "build-sdl2net-so: libSDL2_net.so needs names libc.so or libSDL2.so do not have:" >&2
    echo "$missing" | sed 's/^/  /' >&2
    exit 1
fi
mv -f "$out/libSDL2_net.so.tmp" "$out/libSDL2_net.so"
"$bin/${tool}strip" --strip-all -o "$out/libSDL2_net.so.staged" "$out/libSDL2_net.so"
rm -rf "$obj"

"$bin/${tool}nm" -D --defined-only "$out/libSDL2_net.so" | awk '{print $NF}' | sort -u > "$out/libSDL2_net.exports"
if [[ $update_exports == yes || ! -f "$exports" ]]; then
    mkdir -p "$conf"
    cp "$out/libSDL2_net.exports" "$exports"
    echo "build-sdl2net-so: recorded $(wc -l < "$exports" | tr -d ' ') exports in $exports"
else
    gone=$(comm -23 "$exports" "$out/libSDL2_net.exports")
    if [[ -n $gone ]]; then
        echo "build-sdl2net-so: libSDL2_net.so no longer exports what apps may bind to:" >&2
        echo "$gone" | sed 's/^/  /' >&2
        echo "build-sdl2net-so: keep them, or give it a new SONAME and run with --update-exports" >&2
        exit 1
    fi
fi
echo "build-sdl2net-so: $target -> $out/libSDL2_net.so ($("$bin/${tool}size" "$out/libSDL2_net.so" | awk 'NR==2 {print $1}') bytes of code, libSDL2_net.so.$major)"
