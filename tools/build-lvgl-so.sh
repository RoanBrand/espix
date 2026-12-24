#!/usr/bin/env bash
#
# LVGL as a shared library, one copy for every app that links it rather than its own
# (cmake/espix-lvgl.cmake, SHARED): the LVGL the firmware build fetched, configured by
# user/lvgl/lv_conf.h, which an app built against it compiles with too. docs/USER-MODE.md.
#
#   tools/build-lvgl-so.sh [esp32s31|esp32s3] [--update-exports]
#
# -> build-lvgl-<target>/liblvgl.so          what apps link against; its SONAME is liblvgl.so.<major>
#    build-lvgl-<target>/liblvgl.so.staged   what tools/build-apps.sh stages as /lib/liblvgl.so.<major>
#
# Its exports are checked against user/lvgl/liblvgl.exports.<target>, as libc.so's are: a name
# gone is an ABI break, for a new SONAME; --update-exports records the current list.
#
# Without an MMU (the S3) a library's data is every process's: LVGL keeps its state in one
# lv_global_t per process (user/lvgl/lv_global_espix.c), and what writable data is left is
# user/lvgl/liblvgl.shared.esp32s3, every name in it shared by the processes on purpose; a new
# one fails the build until it is looked at and recorded with --update-exports.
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
              arch=(-march=rv32imafc_zicsr_zifencei_zaamo_zalrsc_zcb_zcmp_zcmt -mabi=ilp32f -mno-cm-popret)
              cflags=(-fPIC -ftls-model=initial-exec) ;;
    esp32s3)  triple=xtensa-esp-elf; gname=xtensa-esp32s3-elf-gcc; tool=xtensa-esp-elf-
              arch=(-mlongcalls)
              cflags=(-fvisibility=default) ;;
    *) echo "build-lvgl-so: no target $target (esp32s31, esp32s3)" >&2; exit 1 ;;
esac

lvgl="$root/managed_components/lvgl__lvgl"
[[ -f "$lvgl/lvgl.h" ]] || { echo "build-lvgl-so: no LVGL at $lvgl; build the firmware once, which fetches it" >&2; exit 1; }
gcc=$(command -v "$gname" || ls -d "$HOME"/.espressif/tools/"$triple"/*/"$triple"/bin/"$gname" 2>/dev/null | tail -1)
[[ -x "$gcc" ]] || { echo "build-lvgl-so: no $gname" >&2; exit 1; }
bin=$(dirname "$gcc")
version_h="$lvgl/include/lvgl/lv_version.h"
major=$(sed -n 's/^#define LVGL_VERSION_MAJOR *\([0-9]*\).*/\1/p' "$version_h" 2>/dev/null)
[[ -n $major ]] || { echo "build-lvgl-so: no LVGL_VERSION_MAJOR in $version_h" >&2; exit 1; }
conf="$root/user/lvgl/lv_conf.h"
exports="$root/user/lvgl/liblvgl.exports.$target"
out="$root/build-lvgl-$target"
split="$root/build-libc-$target/split"

# libc.so first: liblvgl.so needs it, and its build leaves the compiler's helpers for shared objects.
"$root/tools/build-libc.sh" "$target" >/dev/null
espix_pic="$("$root/tools/espix-cc" --target="$target" --build-lib | xargs dirname)/libespix-pic.a"
shared_list="$root/user/lvgl/liblvgl.shared.$target"

mkdir -p "$out"
lock="$out.lock"
for _ in $(seq 1 600); do
    mkdir "$lock" 2>/dev/null && break
    sleep 1
done
[[ -d "$lock" ]] || { echo "build-lvgl-so: $lock is held; remove it if no build is running" >&2; exit 1; }
trap 'rmdir "$lock" 2>/dev/null' EXIT

if [[ $update_exports == no && -f "$out/liblvgl.so" &&
      -z "$(find "$conf" "$0" "$version_h" "$split/libc.so" "$root/user/lvgl/lv_global_espix.c" \
                 -newer "$out/liblvgl.so" 2>/dev/null | head -1)" ]]; then
    echo "build-lvgl-so: $target is up to date (LVGL $major)"
    exit 0
fi

echo "build-lvgl-so: building LVGL $major for $target"
obj="$out/obj"
rm -rf "$obj"
mkdir -p "$obj"
# Position-independent (on the S31, its TLS at an offset the kernel lays out), every name exported,
# and optimised: drawing is the hot path.
export ESPIX_LVGL_CC="$root/tools/espix-cc" ESPIX_LVGL_TARGET="$target" ESPIX_LVGL_DIR="$lvgl" ESPIX_LVGL_OBJ="$obj" \
       ESPIX_LVGL_CONF="$root/user/lvgl" ESPIX_LVGL_FLAGS="${cflags[*]}"
srcs=$(cd "$lvgl" && find src -name '*.c')
[[ $target == esp32s3 ]] && srcs="$srcs
../../user/lvgl/lv_global_espix.c"
printf '%s\n' "$srcs" | xargs -P "$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)" -n 1 sh -c '
    o="$ESPIX_LVGL_OBJ/$(printf %s "$1" | tr / _ | sed "s/\.c$/.o/; s/^[._]*//")"
    "$ESPIX_LVGL_CC" --target="$ESPIX_LVGL_TARGET" -c $ESPIX_LVGL_FLAGS -O2 \
        -DLV_CONF_INCLUDE_SIMPLE -I"$ESPIX_LVGL_DIR" -I"$ESPIX_LVGL_DIR/src" -I"$ESPIX_LVGL_CONF" \
        "$ESPIX_LVGL_DIR/$1" -o "$o" || { echo "build-lvgl-so: $1 does not compile" >&2; exit 255; }
' sh
if [[ $target == esp32s31 ]]; then
    # libc.so's compiler helpers, for the same reason: libgcc's are partly position-dependent. Calls
    # inside LVGL bind inside it.
    (cd "$obj" && "$bin/${tool}ar" x "$espix_pic" rt.o)
    rtlibs=("$split/libgcc-pic.a")
    [[ -f "$split/librt-pic.a" ]] && rtlibs+=("$split/librt-pic.a")
    if ! "$gcc" "${arch[@]}" -shared -nostdlib -Wl,-soname="liblvgl.so.$major" -Wl,--build-id=sha1 -Wl,-z,now \
            -Wl,--hash-style=gnu -Wl,-z,noexecstack -Wl,--gc-sections -Wl,-Bsymbolic-functions "$obj"/*.o -L"$split" -lc \
            -Wl,--start-group "${rtlibs[@]}" -Wl,--end-group -Wl,--exclude-libs,libgcc-pic.a:librt-pic.a \
            -o "$out/liblvgl.so.tmp" > "$out/link.log" 2>&1; then
        cat "$out/link.log" >&2
        exit 1
    fi
    if "$bin/${tool}readelf" -d "$out/liblvgl.so.tmp" | grep -q TEXTREL; then
        echo "build-lvgl-so: liblvgl.so has text relocations" >&2
        exit 1
    fi
    # Every name it needs is libc.so's, or the kernel would refuse the first app that links it.
    missing=$(comm -23 <("$bin/${tool}nm" -D --undefined-only "$out/liblvgl.so.tmp" | awk '$1 == "U" {print $2}' | sort -u) \
                       <("$bin/${tool}nm" -D --defined-only "$split/libc.so" | awk '{print $NF}' | sort -u))
    if [[ -n $missing ]]; then
        echo "build-lvgl-so: liblvgl.so needs names libc.so does not have:" >&2
        echo "$missing" | sed 's/^/  /' >&2
        exit 1
    fi
else
    # As the S3's libc.so: what it does not define, libc.so and the kernel answer when it loads. libespix's
    # calls are not theirs, so a library carries the ones it makes, hidden, as an app does; they keep no state.
    if ! "$gcc" "${arch[@]}" -shared -nostdlib -Wl,-soname="liblvgl.so.$major" -Wl,--build-id=sha1 \
            -Wl,--gc-sections -Wl,-Bsymbolic-functions "$obj"/*.o "$(dirname "$espix_pic")/libespix.a" \
            -Wl,--exclude-libs,ALL -o "$out/liblvgl.so.tmp" > "$out/link.log" 2>&1; then
        cat "$out/link.log" >&2
        exit 1
    fi
    python3 "$root/tools/check-abi.py" --app "$out/liblvgl.so.tmp" --target "$target" || exit 1
    # The writable data every process shares: only what is recorded, each looked at.
    "$bin/${tool}objdump" -t "$out/liblvgl.so.tmp" | awk '$4 ~ /^\.(s?data|s?bss)$/ && $NF !~ /^\./ {print $NF}' \
        | sort -u > "$out/liblvgl.shared"
    if [[ $update_exports == no && -f "$shared_list" ]]; then
        new_shared=$(comm -23 "$out/liblvgl.shared" "$shared_list")
        if [[ -n $new_shared ]]; then
            echo "build-lvgl-so: liblvgl.so has writable data every process would share:" >&2
            echo "$new_shared" | sed 's/^/  /' >&2
            echo "build-lvgl-so: move it into lv_global_t, or record it with --update-exports" >&2
            exit 1
        fi
    else
        cp "$out/liblvgl.shared" "$shared_list"
        echo "build-lvgl-so: recorded $(wc -l < "$shared_list" | tr -d ' ') shared names in $shared_list"
    fi
fi
mv -f "$out/liblvgl.so.tmp" "$out/liblvgl.so"
if [[ $target == esp32s3 ]]; then
    "$bin/${tool}strip" --strip-all -R .xt.prop -R .xt.lit -R .comment -R .xtensa.info \
        -o "$out/liblvgl.so.staged" "$out/liblvgl.so"
else
    "$bin/${tool}strip" --strip-all -o "$out/liblvgl.so.staged" "$out/liblvgl.so"
fi
rm -rf "$obj"

"$bin/${tool}nm" -D --defined-only "$out/liblvgl.so" | awk '{print $NF}' | sort -u > "$out/liblvgl.exports"
if [[ $update_exports == yes || ! -f "$exports" ]]; then
    cp "$out/liblvgl.exports" "$exports"
    echo "build-lvgl-so: recorded $(wc -l < "$exports" | tr -d ' ') exports in $exports"
else
    gone=$(comm -23 "$exports" "$out/liblvgl.exports")
    if [[ -n $gone ]]; then
        echo "build-lvgl-so: liblvgl.so no longer exports what apps may bind to:" >&2
        echo "$gone" | sed 's/^/  /' >&2
        echo "build-lvgl-so: keep them, or give it a new SONAME and run with --update-exports" >&2
        exit 1
    fi
fi
echo "build-lvgl-so: $target -> $out/liblvgl.so ($("$bin/${tool}size" "$out/liblvgl.so" | awk 'NR==2 {print $1}') bytes of code, liblvgl.so.$major)"
