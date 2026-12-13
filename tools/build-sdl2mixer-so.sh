#!/usr/bin/env bash
#
# SDL_mixer as a shared library, beside SDL2 and for the same reason: one copy
# for every app that links it (tools/fetch-sdl2mixer.py). The vendored decoders
# are built -- WAV, FLAC (dr_flac), MP3 (minimp3), OGG (stb_vorbis) -- and the
# codecs that would be loaded from the system are not. MIDI is off: there is no
# synth on espix yet, so MIDI-only music is silent, which is where the native
# Doom's music already is.
#
#   tools/build-sdl2mixer-so.sh [esp32s31] [--update-exports]
#
# -> build-sdl2mixer-<target>/libSDL2_mixer.so          what apps link against
#    build-sdl2mixer-<target>/libSDL2_mixer.so.staged   what build-apps.sh stages as /lib/libSDL2_mixer.so.<major>
#
# Its exports are checked against user/sdl2mixer/libSDL2_mixer.exports.<target>,
# and its undefined names against libc.so and libSDL2.so: the S31's loader binds
# a library by name, and one it cannot answer is refused when an app links it.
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
    *) echo "build-sdl2mixer-so: no target $target (esp32s31)" >&2; exit 1 ;;
esac

mix="$root/external/sdl2mixer"
[[ -f "$mix/include/SDL_mixer.h" ]] || { echo "build-sdl2mixer-so: no SDL_mixer at $mix; tools/fetch-sdl2mixer.py fetches it" >&2; exit 1; }
gcc=$(command -v "$gname" || ls -d "$HOME"/.espressif/tools/"$triple"/*/"$triple"/bin/"$gname" 2>/dev/null | tail -1)
[[ -x "$gcc" ]] || { echo "build-sdl2mixer-so: no $gname" >&2; exit 1; }
bin=$(dirname "$gcc")
version_h="$mix/include/SDL_mixer.h"
major=$(sed -n 's/^#define SDL_MIXER_MAJOR_VERSION *\([0-9]*\).*/\1/p' "$version_h" 2>/dev/null)
[[ -n $major ]] || { echo "build-sdl2mixer-so: no SDL_MIXER_MAJOR_VERSION in $version_h" >&2; exit 1; }
conf="$root/user/sdl2mixer"
exports="$conf/libSDL2_mixer.exports.$target"
out="$root/build-sdl2mixer-$target"
split="$root/build-libc-$target/split"

# SDL2 first: libSDL2_mixer.so links it, and libSDL2.so needs libc.so.
"$root/tools/build-sdl2-so.sh" "$target" >/dev/null
sdlout="$root/build-sdl2-$target"

deps=("$0" "$version_h" "$split/libc.so" "$sdlout/libSDL2.so")
if [[ $update_exports == no && -f "$out/libSDL2_mixer.so" &&
      -z "$(find "${deps[@]}" -newer "$out/libSDL2_mixer.so" 2>/dev/null | head -1)" &&
      -z "$(find "$mix/src" "$mix/include" -newer "$out/libSDL2_mixer.so" 2>/dev/null | head -1)" ]]; then
    echo "build-sdl2mixer-so: $target is up to date (SDL_mixer $major)"
    exit 0
fi

mkdir -p "$out"
lock="$out.lock"
for _ in $(seq 1 600); do
    mkdir "$lock" 2>/dev/null && break
    sleep 1
done
[[ -d "$lock" ]] || { echo "build-sdl2mixer-so: $lock is held; remove it if no build is running" >&2; exit 1; }
trap 'rmdir "$lock" 2>/dev/null' EXIT

echo "build-sdl2mixer-so: building SDL_mixer $major for $target"
obj="$out/obj"
rm -rf "$obj"
mkdir -p "$obj"

# The vendored decoders only: no libmpg123, libvorbis, libFLAC, fluidsynth,
# timidity, libxmp, libmodplug, libopus or libwavpack.
srcs=(
    "$mix"/src/*.c
    "$mix"/src/codecs/load_aiff.c
    "$mix"/src/codecs/load_voc.c
    "$mix"/src/codecs/mp3utils.c
    "$mix"/src/codecs/music_wav.c
    "$mix"/src/codecs/music_minimp3.c
    "$mix"/src/codecs/music_drflac.c
    "$mix"/src/codecs/music_ogg_stb.c
)
export ESPIX_SDLMIX_CC="$root/tools/espix-cc" ESPIX_SDLMIX_TARGET="$target" ESPIX_SDLMIX_OBJ="$obj"
export ESPIX_SDLMIX_FLAGS="${cflags[*]} -DMUSIC_WAV -DMUSIC_MP3_MINIMP3 -DMUSIC_FLAC_DRFLAC -DMUSIC_OGG -DOGG_USE_STB"
export ESPIX_SDLMIX_INCS="-I$mix/include -I$mix/src -I$mix/src/codecs -I$root/external/sdl2/include -I$root/user/sdl2"
export ESPIX_SDLMIX_MIX="$mix"
printf '%s\n' "${srcs[@]}" | xargs -P "$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)" -n 1 sh -c '
    f="$1"
    o="$ESPIX_SDLMIX_OBJ/$(printf %s "$f" | sed "s|^$ESPIX_SDLMIX_MIX/||; s|/|_|g; s|\.c$|.o|")"
    $ESPIX_SDLMIX_CC --target="$ESPIX_SDLMIX_TARGET" -c $ESPIX_SDLMIX_FLAGS -O2 -Wall $ESPIX_SDLMIX_INCS \
        -D__ESPIX__=1 "$f" -o "$o" 2> "$o.err" || { echo "build-sdl2mixer-so: $f does not compile" >&2; exit 255; }
' sh

rtlibs=("$split/libgcc-pic.a")
[[ -f "$split/librt-pic.a" ]] && rtlibs+=("$split/librt-pic.a")
if ! "$gcc" "${arch[@]}" -shared -nostdlib -Wl,-soname="libSDL2_mixer.so.$major" -Wl,--build-id=sha1 -Wl,-z,now \
        -Wl,--hash-style=gnu -Wl,-z,noexecstack -Wl,--gc-sections -Wl,-Bsymbolic-functions \
        "$obj"/*.o -L"$split" -lc -L"$sdlout" -lSDL2 \
        -Wl,--start-group "${rtlibs[@]}" -Wl,--end-group -Wl,--exclude-libs,libgcc-pic.a:librt-pic.a \
        -o "$out/libSDL2_mixer.so.tmp" > "$out/link.log" 2>&1; then
    cat "$out/link.log" >&2
    exit 1
fi
if "$bin/${tool}readelf" -d "$out/libSDL2_mixer.so.tmp" | grep -q TEXTREL; then
    echo "build-sdl2mixer-so: libSDL2_mixer.so has text relocations" >&2
    exit 1
fi
known=$("$bin/${tool}nm" -D --defined-only "$split/libc.so" "$sdlout/libSDL2.so" | awk '{print $NF}' | sort -u)
missing=$(comm -23 <("$bin/${tool}nm" -D --undefined-only "$out/libSDL2_mixer.so.tmp" | awk '$1 == "U" {print $2}' | sort -u) <(printf '%s\n' "$known"))
if [[ -n $missing ]]; then
    echo "build-sdl2mixer-so: libSDL2_mixer.so needs names libc.so or libSDL2.so do not have:" >&2
    echo "$missing" | sed 's/^/  /' >&2
    exit 1
fi
mv -f "$out/libSDL2_mixer.so.tmp" "$out/libSDL2_mixer.so"
"$bin/${tool}strip" --strip-all -o "$out/libSDL2_mixer.so.staged" "$out/libSDL2_mixer.so"
rm -rf "$obj"

"$bin/${tool}nm" -D --defined-only "$out/libSDL2_mixer.so" | awk '{print $NF}' | sort -u > "$out/libSDL2_mixer.exports"
if [[ $update_exports == yes || ! -f "$exports" ]]; then
    mkdir -p "$conf"
    cp "$out/libSDL2_mixer.exports" "$exports"
    echo "build-sdl2mixer-so: recorded $(wc -l < "$exports" | tr -d ' ') exports in $exports"
else
    gone=$(comm -23 "$exports" "$out/libSDL2_mixer.exports")
    if [[ -n $gone ]]; then
        echo "build-sdl2mixer-so: libSDL2_mixer.so no longer exports what apps may bind to:" >&2
        echo "$gone" | sed 's/^/  /' >&2
        echo "build-sdl2mixer-so: keep them, or give it a new SONAME and run with --update-exports" >&2
        exit 1
    fi
fi
echo "build-sdl2mixer-so: $target -> $out/libSDL2_mixer.so ($("$bin/${tool}size" "$out/libSDL2_mixer.so" | awk 'NR==2 {print $1}') bytes of code, libSDL2_mixer.so.$major)"
