#!/usr/bin/env bash
#
# SDL2 as a shared library, one copy for every app that links it rather than its
# own (cmake/espix-sdl2.cmake): upstream's tree (tools/fetch-sdl2.py), configured
# by user/sdl2/SDL_config_espix.h, plus the port's own sources in user/sdl2/.
# docs/SDL.md. docs/USER-MODE.md for the loader this is for.
#
#   tools/build-sdl2-so.sh [esp32s31|esp32s3] [--update-exports]
#
# -> build-sdl2-<target>/libSDL2.so          what apps link against; its SONAME is libSDL2.so.<major>
#    build-sdl2-<target>/libSDL2.so.staged   what tools/build-apps.sh stages as /lib/libSDL2.so.<major>
#
# Its exports are checked against user/sdl2/libSDL2.exports.<target>, as libc.so's are: a name
# gone is an ABI break, for a new SONAME; --update-exports records the current list. Its undefined
# names are checked against libc.so: the S31's loader binds a library by name, and one it cannot
# answer is refused when the first app links it.
#
set -euo pipefail
# The recorded lists are in C order; comm needs every list sorted the same way.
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
              arch=($("$root/tools/espix-cc" --target=esp32s31 --arch))
              cflags=(-fPIC -ftls-model=initial-exec -fvisibility=hidden) ;;
    esp32s3)
        echo "build-sdl2-so: SDL2 is not built for the S3 yet." >&2
        echo "  Without an MMU a library's writable data is every process's, and SDL2 has ~23 KB of" >&2
        echo "  globals with no per-process handle: LVGL's lv_global_t is one (user/lvgl), SDL2's is" >&2
        echo "  not. docs/SDL.md says what would make it possible." >&2
        exit 1 ;;
    *) echo "build-sdl2-so: no target $target (esp32s31, esp32s3)" >&2; exit 1 ;;
esac

sdl="$root/external/sdl2"
[[ -f "$sdl/include/SDL.h" ]] || { echo "build-sdl2-so: no SDL2 at $sdl; tools/fetch-sdl2.py fetches it" >&2; exit 1; }
gcc=$(command -v "$gname" || ls -d "$HOME"/.espressif/tools/"$triple"/*/"$triple"/bin/"$gname" 2>/dev/null | tail -1)
[[ -x "$gcc" ]] || { echo "build-sdl2-so: no $gname" >&2; exit 1; }
bin=$(dirname "$gcc")
version_h="$sdl/include/SDL_version.h"
major=$(sed -n 's/^#define SDL_MAJOR_VERSION *\([0-9]*\).*/\1/p' "$version_h" 2>/dev/null)
[[ -n $major ]] || { echo "build-sdl2-so: no SDL_MAJOR_VERSION in $version_h" >&2; exit 1; }
conf="$root/user/sdl2"
exports="$conf/libSDL2.exports.$target"
out="$root/build-sdl2-$target"
split="$root/build-libc-$target/split"

# libc.so first: libSDL2.so needs it, and its build leaves the compiler's helpers for shared objects.
"$root/tools/build-libc.sh" "$target" >/dev/null

deps=("$conf/SDL_config_espix.h" "$0" "$version_h" "$split/libc.so" "$split/libgcc-pic.a")
[[ -d "$conf/patches" ]] && deps+=("$conf"/patches/*.patch)
# The port's own sources: a backend edited must rebuild the library.
deps+=("$conf"/*.c "$conf"/*.h "$root"/components/espix_display/include/espix_draw.h)
if [[ $update_exports == no && -f "$out/libSDL2.so" &&
      -z "$(find "${deps[@]}" -newer "$out/libSDL2.so" 2>/dev/null | head -1)" &&
      -z "$(find "$sdl/src" "$sdl/include" -newer "$out/libSDL2.so" 2>/dev/null | head -1)" ]]; then
    echo "build-sdl2-so: $target is up to date (SDL2 $major)"
    exit 0
fi

mkdir -p "$out"
lock="$out.lock"
for _ in $(seq 1 600); do
    mkdir "$lock" 2>/dev/null && break
    sleep 1
done
[[ -d "$lock" ]] || { echo "build-sdl2-so: $lock is held; remove it if no build is running" >&2; exit 1; }
trap 'rmdir "$lock" 2>/dev/null' EXIT

echo "build-sdl2-so: building SDL2 $major for $target"
obj="$out/obj"
rm -rf "$obj"
mkdir -p "$obj"

# SDL's own CMake common list, with the platform backends it would add on a host that
# espix is not, and without src/libm: picolibc has the math functions, and SDL's fdlibm
# copies typedef u_int32_t as unsigned int, which on rv32 is a different type from the
# uint32_t sys/types.h defines (docs/SDL.md).
srcs=(
    "$sdl"/src/*.c
    "$sdl"/src/atomic/*.c
    "$sdl"/src/audio/*.c "$sdl"/src/audio/dummy/*.c
    "$sdl"/src/core/unix/*.c
    "$sdl"/src/cpuinfo/*.c
    "$sdl"/src/dynapi/*.c
    "$sdl"/src/events/*.c
    "$sdl"/src/file/*.c
    "$sdl"/src/filesystem/unix/*.c
    "$sdl"/src/haptic/*.c "$sdl"/src/haptic/dummy/*.c
    "$sdl"/src/hidapi/*.c
    "$sdl"/src/joystick/*.c "$sdl"/src/joystick/dummy/*.c
    "$sdl"/src/loadso/dlopen/*.c
    "$sdl"/src/locale/*.c "$sdl"/src/locale/dummy/*.c
    "$sdl"/src/misc/*.c "$sdl"/src/misc/dummy/*.c
    "$sdl"/src/power/*.c
    "$sdl"/src/render/*.c "$sdl"/src/render/software/*.c
    "$sdl"/src/sensor/*.c "$sdl"/src/sensor/dummy/*.c
    "$sdl"/src/stdlib/*.c
    "$sdl"/src/thread/*.c "$sdl"/src/thread/pthread/*.c
    "$sdl"/src/timer/*.c "$sdl"/src/timer/unix/*.c
    "$sdl"/src/video/*.c "$sdl"/src/video/dummy/*.c "$sdl"/src/video/yuv2rgb/*.c
)
# The port's own sources: the espix video and audio backends.
for f in "$conf"/*.c; do [[ -f $f ]] && srcs+=("$f"); done

export ESPIX_SDL_CC="$root/tools/espix-cc" ESPIX_SDL_TARGET="$target" ESPIX_SDL_OBJ="$obj"
export ESPIX_SDL_FLAGS="${cflags[*]}"
export ESPIX_SDL_INCS="-I$sdl/include -I$conf -I$sdl/src -I$root/components/espix_proc/include -I$root/components/espix_display/include -I$root/components/espix_audio/include"
export ESPIX_SDL_SDL="$sdl"
printf '%s\n' "${srcs[@]}" | xargs -P "$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)" -n 1 sh -c '
    f="$1"
    o="$ESPIX_SDL_OBJ/$(printf %s "$f" | sed "s|^$ESPIX_SDL_SDL/||; s|/|_|g; s|\.c$|.o|")"
    $ESPIX_SDL_CC --target="$ESPIX_SDL_TARGET" -c $ESPIX_SDL_FLAGS -O2 -Wall $ESPIX_SDL_INCS \
        -D__ESPIX__=1 "$f" -o "$o" 2> "$o.err" || { echo "build-sdl2-so: $f does not compile" >&2; exit 255; }
' sh

rtlibs=("$split/libgcc-pic.a")
[[ -f "$split/librt-pic.a" ]] && rtlibs+=("$split/librt-pic.a")
if ! "$gcc" "${arch[@]}" -shared -nostdlib -Wl,-soname="libSDL2.so.$major" -Wl,--build-id=sha1 -Wl,-z,now \
        -Wl,--hash-style=gnu -Wl,-z,noexecstack -Wl,--gc-sections -Wl,-Bsymbolic-functions \
        "$obj"/*.o -L"$split" -lc \
        -Wl,--start-group "${rtlibs[@]}" -Wl,--end-group -Wl,--exclude-libs,libgcc-pic.a:librt-pic.a \
        -o "$out/libSDL2.so.tmp" > "$out/link.log" 2>&1; then
    cat "$out/link.log" >&2
    exit 1
fi
if "$bin/${tool}readelf" -d "$out/libSDL2.so.tmp" | grep -q TEXTREL; then
    echo "build-sdl2-so: libSDL2.so has text relocations" >&2
    exit 1
fi
# Every name it needs is libc.so's, or the S31's loader would refuse the first app that links it.
missing=$(comm -23 <("$bin/${tool}nm" -D --undefined-only "$out/libSDL2.so.tmp" | awk '$1 == "U" {print $2}' | sort -u) \
                   <("$bin/${tool}nm" -D --defined-only "$split/libc.so" | awk '{print $NF}' | sort -u))
if [[ -n $missing ]]; then
    echo "build-sdl2-so: libSDL2.so needs names libc.so does not have:" >&2
    echo "$missing" | sed 's/^/  /' >&2
    exit 1
fi
mv -f "$out/libSDL2.so.tmp" "$out/libSDL2.so"
"$bin/${tool}strip" --strip-all -o "$out/libSDL2.so.staged" "$out/libSDL2.so"
rm -rf "$obj"

"$bin/${tool}nm" -D --defined-only "$out/libSDL2.so" | awk '{print $NF}' | sort -u > "$out/libSDL2.exports"
if [[ $update_exports == yes || ! -f "$exports" ]]; then
    cp "$out/libSDL2.exports" "$exports"
    echo "build-sdl2-so: recorded $(wc -l < "$exports" | tr -d ' ') exports in $exports"
else
    gone=$(comm -23 "$exports" "$out/libSDL2.exports")
    if [[ -n $gone ]]; then
        echo "build-sdl2-so: libSDL2.so no longer exports what apps may bind to:" >&2
        echo "$gone" | sed 's/^/  /' >&2
        echo "build-sdl2-so: keep them, or give it a new SONAME and run with --update-exports" >&2
        exit 1
    fi
fi
echo "build-sdl2-so: $target -> $out/libSDL2.so ($("$bin/${tool}size" "$out/libSDL2.so" | awk 'NR==2 {print $1}') bytes of code, libSDL2.so.$major)"
