#!/usr/bin/env bash
#
# The apps' picolibc: the kernel's own source (Espressif's tag for this
# toolchain), built with espix's options rather than IDF's. docs/USER-MODE.md.
#
#   tools/build-libc.sh [esp32s3|esp32s31] [--update-exports]
#
# -> build-libc-<target>/include, lib/libc.a     picolibc as built
#
# The S31's libc.so is all of libc with libespix, the OS layer, inside it, as musl's is:
#    build-libc-<target>/split/libc.so           position-independent; each process gets its own
#                                                data, and apps bind to it by name (DT_NEEDED)
#    build-libc-<target>/split/libc-all.a        the same libc for a -static app
# libc.so's exports are checked against user/libc.exports.<target>: a name gone is an ABI break,
# for a new SONAME; --update-exports records the current list.
#
# The S3's has no MMU, so a shared library cannot give each process its data: libc is split.
#    build-libc-<target>/split/libc-app.a        what each app links: state and allocation
#    build-libc-<target>/split/libc.so           what every app shares, a shared object
#    build-libc-<target>/split/libc.syms         the shared part's names
#    build-libc-<target>/split/libc-builtin.a    the shared part for the image of a kernel
#                                                without PSRAM to load it into
#
# errno is a call (__errno) and picolibc itself keeps nothing thread-local.
#
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
update_exports=no
if [[ ${2:-} == --update-exports || ${1:-} == --update-exports ]]; then
    update_exports=yes
    [[ ${1:-} == --update-exports ]] && shift
fi
target=${1:-$(head -n1 "$root/.espix/active" 2>/dev/null || echo esp32s31)}
tag=esp-1.8.10_20251204
meson_version=1.6.1
rt_version=21.1.3       # LLVM's compiler-rt
rt_sha=143b6ac5278788a9010f2464e77627945c1633706bb571b664e14a5350670d93

cache="$root/build-libc-src"
src="$cache/picolibc-$tag"
out="$root/build-libc-$target"

case "$target" in
    esp32s31)
        triple=riscv32-esp-elf; gname=riscv32-esp-elf-gcc; tool=riscv32-esp-elf-
        family=riscv32; cpu=riscv
        # As espix-cc builds a U-mode app; position-independent, for libc.so.
        arch=($("$root/tools/espix-cc" --target=esp32s31 --arch))
        core=(-march=rv32imafc_zicsr_zifencei_zaamo_zalrsc_zcb_zcmp_zcmt -mabi=ilp32f)   # the toolchain's libgcc for it
        libc_flags=(-fPIC -include "$root/user/include/espix_builtins.h")
        dtors=.fini_array
        # The allocator is the app's own (nano-malloc, wrapped by libespix), not the kernel's; libc whole.
        split_opts=(--own-alloc --whole)
        ;;
    esp32s3)
        triple=xtensa-esp-elf; gname=xtensa-esp32s3-elf-gcc; tool=xtensa-esp-elf-
        family=xtensa; cpu=esp32s3
        # As espix-cc builds an app without an MMU: a shared object.
        arch=(-mlongcalls -fPIC)
        core=("${arch[@]}")
        libc_flags=()
        # GCC for Xtensa emits the legacy .dtors, run in name order: atexit's runner goes first.
        dtors=.dtors.00000
        split_opts=()
        ;;
    *) echo "build-libc: no target $target (esp32s31, esp32s3)" >&2; exit 1 ;;
esac

gcc=$(command -v "$gname" || ls -d "$HOME"/.espressif/tools/"$triple"/*/"$triple"/bin/"$gname" 2>/dev/null | tail -1)
[[ -x "$gcc" ]] || { echo "build-libc: no $gname" >&2; exit 1; }
bin=$(dirname "$gcc")
ninja=$(command -v ninja || ls -d "$HOME"/.espressif/tools/ninja/*/ninja 2>/dev/null | tail -1)
[[ -x "$ninja" ]] || { echo "build-libc: no ninja" >&2; exit 1; }
# IDF's Python has venv everywhere; a distribution's python3 may not (Debian splits it out).
py=python3
if eval "$("$root/tools/idf.sh" --env 2>/dev/null)" 2>/dev/null && [[ -x "${ESPIX_PYTHON:-}" ]]; then
    py=$ESPIX_PYTHON
fi

# An app's make may have exported espix-cc as CC: meson would run it, and that would wait here for the lock.
unset CC CXX AR CFLAGS CXXFLAGS CPPFLAGS LDFLAGS

# One build at a time: espix-cc runs this on every link. mkdir is atomic on macOS and Linux alike.
lock="$out.lock"
mkdir -p "$(dirname "$out")"
for _ in $(seq 1 600); do
    mkdir "$lock" 2>/dev/null && break
    sleep 1
done
[[ -d "$lock" ]] || { echo "build-libc: $lock is held; remove it if no build is running" >&2; exit 1; }
trap 'rmdir "$lock" 2>/dev/null' EXIT

# The library, rebuilt when this script or one of espix's picolibc patches changes.
stamp="$out/.built-$tag"
patches=("$root"/tools/picolibc-*.patch)
if [[ ! -f "$stamp" || ! -f "$out/lib/libc.a" || "$0" -nt "$stamp" ||
      -n "$(find "${patches[@]}" -newer "$stamp" 2>/dev/null)" ]]; then
    mkdir -p "$cache"
    if [[ ! -d "$src" ]]; then
        echo "build-libc: fetching picolibc $tag"
        git clone -q --depth 1 --branch "$tag" https://github.com/espressif/picolibc.git "$src.tmp"
        mv "$src.tmp" "$src"
    fi
    git -C "$src" checkout -q -- .      # a patch may have changed since it was applied
    for p in "${patches[@]}"; do
        git -C "$src" apply "$p" || { echo "build-libc: $p does not apply to picolibc $tag" >&2; exit 1; }
    done
    if [[ ! -x "$cache/venv/bin/meson" ]]; then
        echo "build-libc: installing meson $meson_version"
        "$py" -m venv "$cache/venv"
        "$cache/venv/bin/pip" install -q "meson==$meson_version"
    fi

    work="$out/work"
    rm -rf "$work" "$out/include" "$out/lib" "$out/split"
    mkdir -p "$work"
    cargs=$(printf "'%s', " "${arch[@]}" ${libc_flags[@]+"${libc_flags[@]}"})
    cat > "$work/cross.txt" <<EOF
[binaries]
c = '$gcc'
ar = '$bin/${tool}ar'
as = '$gcc'
nm = '$bin/${tool}nm'
strip = '$bin/${tool}strip'

[host_machine]
system = 'none'
cpu_family = '$family'
cpu = '$cpu'
endian = 'little'

[properties]
skip_sanity_check = true

[built-in options]
c_args = [${cargs}'-ffunction-sections', '-fdata-sections']
EOF

    # UTF-8 (mb-capable) is off: in this picolibc it forces wide %ls into the
    # double printf, which then reads the locale, a per-process variable, and
    # could no longer be shared. Atomic ungetc is off: stdio locks anyway, and its
    # AMOs would be in shared code the S31's loader cannot rewrite per app.
    echo "build-libc: building picolibc $tag for $target"
    PATH="$(dirname "$ninja"):$PATH" "$cache/venv/bin/meson" setup "$work/build" "$src" \
        --cross-file "$work/cross.txt" --prefix "$out" --libdir lib --includedir include \
        -Dbuildtype=minsize -Dmultilib=false -Dspecsdir=none -Dtests=false \
        -Dpicocrt=false -Dsemihost=false \
        -Dthread-local-storage=false -Derrno-function=__errno -Dnewlib-global-errno=false \
        -Dposix-console=true -Dnewlib-have-fcntl=true -Dstdio-locking=true \
        -Dformat-default=double -Dio-long-long=true -Dio-long-double=true -Dio-pos-args=true -Dio-percent-b=true \
        -Dprintf-percent-n=false -Dio-wchar=false -Dmb-capable=false \
        -Dwant-math-errno=true -Dassert-verbose=true -Datomic-ungetc=false \
        > "$work/setup.log"
    PATH="$(dirname "$ninja"):$PATH" "$cache/venv/bin/meson" install -C "$work/build" > "$work/build.log"
    touch "$stamp"
fi

# The split needs the OS layer under libc: libespix, and what the kernel provides.
espix_lib=$("$root/tools/espix-cc" --target="$target" --build-lib)
espix_pic="$(dirname "$espix_lib")/libespix-pic.a"
os_names="$root/user/libc-os.$target"
os_opt=()
[[ -f "$os_names" ]] && os_opt=(--os-names "$os_names")
exports="$root/user/libc.exports.$target"
split="$out/split"
deps=("$out/lib/libc.a" "$espix_lib" "$root/tools/libc-split.py" "$root/user/libc.dynlist"
      "$root"/user/libgcc/*.c "$0")
[[ -f "$os_names" ]] && deps+=("$os_names")
[[ -f "$espix_pic" ]] && deps+=("$espix_pic")
if [[ $update_exports == no && -f "$split/libc.so" && ( $target != esp32s3 || -f "$split/libc-builtin.a" ) &&
      -z "$(find "${deps[@]}" -newer "$split/libc.so" 2>/dev/null | head -1)" ]]; then
    echo "build-libc: $target is up to date ($tag)"
    exit 0
fi
"$py" -I "$root/tools/libc-split.py" --tool "$bin/$tool" --libc "$out/lib/libc.a" \
    --os "$espix_lib" ${os_opt[@]+"${os_opt[@]}"} --dtors "$dtors" ${split_opts[@]+"${split_opts[@]}"} \
    --rt "$("$gcc" "${core[@]}" -print-libgcc-file-name)" --out "$split"

if [[ $target == esp32s3 ]]; then
    # libgcc stays out: its S3 build is not position-independent, so the kernel answers its helpers.
    if ! "$gcc" "${arch[@]}" -shared -nostdlib -Wl,--gc-sections -Wl,-soname=libc.so -Wl,--build-id=sha1 \
            -Wl,--whole-archive "$split/libc-shared.a" -Wl,--no-whole-archive -o "$split/libc.so.tmp" \
            > "$split/link.log" 2>&1; then
        cat "$split/link.log" >&2
        exit 1
    fi
    mv -f "$split/libc.so.tmp" "$split/libc.so"
    "$bin/${tool}strip" --strip-all -R .xt.prop -R .xt.lit -R .comment -R .xtensa.info \
        -o "$split/libc.so.staged" "$split/libc.so"
else
    # picolibc's allocator becomes __real_*: libespix's wraps it by name (malloc.c), for apps and libc alike.
    work="$split/so"
    rm -rf "$work"
    mkdir -p "$work"
    (cd "$work" && "$bin/${tool}ar" x "$split/libc-all.a")
    renames=()
    for n in malloc free calloc realloc malloc_usable_size; do
        renames+=(--redefine-sym "$n=__real_$n")
    done
    for m in $("$bin/${tool}nm" -A --defined-only "$split/libc-all.a" 2>/dev/null |
               awk '$NF ~ /^(malloc|free|calloc|realloc|malloc_usable_size)$/ { split($1, a, ":"); print a[2] }' | sort -u); do
        "$bin/${tool}objcopy" "${renames[@]}" "$work/$m"
    done
    # libc.so runs constructors and destructors from each object's dynamic section (libespix/start.c).
    for m in $("$bin/${tool}nm" -A --defined-only "$split/libc-all.a" 2>/dev/null |
               awk '$NF ~ /^__libc_(init|fini)_array$/ { split($1, a, ":"); print a[2] }' | sort -u); do
        rm -f "$work/$m"
    done
    rm -f "$split/libc-so.a"
    (cd "$work" && "$bin/${tool}ar" rcs "$split/libc-so.a" *.o)
    rm -rf "$work"
    # The compiler's helpers inside libc.so, hidden. The toolchain builds some of libgcc
    # position-dependent, which a shared object cannot hold: those come from LLVM's compiler-rt, the
    # same ABI, and from user/libgcc.
    rt_src="$cache/compiler-rt-$rt_version"
    if [[ ! -d "$rt_src" ]]; then
        echo "build-libc: fetching compiler-rt $rt_version"
        rm -rf "$rt_src.tmp"
        mkdir -p "$rt_src.tmp"
        curl -fsSL -o "$rt_src.tar.xz" "https://github.com/llvm/llvm-project/releases/download/llvmorg-$rt_version/compiler-rt-$rt_version.src.tar.xz"
        "$py" -c 'import hashlib, sys; sys.exit(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest() != sys.argv[2])' \
            "$rt_src.tar.xz" "$rt_sha" || { echo "build-libc: compiler-rt is not the file it should be" >&2; exit 1; }
        tar xJf "$rt_src.tar.xz" -C "$rt_src.tmp" --strip-components=1
        rm "$rt_src.tar.xz"
        mv "$rt_src.tmp" "$rt_src"
    fi
    rt="$split/rt"
    rm -rf "$rt"
    mkdir -p "$rt/gcc"
    pos_dep() { "$bin/${tool}readelf" -r "$1" | grep -E 'R_RISCV_(HI20|LO12_I|LO12_S)' > /dev/null; }
    (cd "$rt/gcc" && "$bin/${tool}ar" x "$("$gcc" "${core[@]}" -print-libgcc-file-name)")
    for m in "$rt"/gcc/*.o; do
        if pos_dep "$m"; then rm -f "$m"; fi
    done
    # Each shared object carries the ones it needs, as it would libgcc's own.
    for f in "$root"/user/libgcc/*.c "$rt_src"/lib/builtins/{clzsi2,divdf3,muldc3,mulsc3}.c; do
        "$gcc" "${arch[@]}" -fPIC -O2 -Wall -c "$f" -o "$rt/gcc/$(basename "${f%.c}").o"
    done
    rm -f "$split/libgcc-pic.a"
    "$bin/${tool}ar" rcs "$split/libgcc-pic.a" "$rt"/gcc/*.o
    rm -rf "$rt"
    # Calls inside libc bind inside it, except the allocator's, which an app may replace; data never.
    if ! "$gcc" "${arch[@]}" -shared -nostdlib -Wl,-soname=libc.so -Wl,--build-id=sha1 -Wl,-z,now \
            -Wl,--hash-style=gnu -Wl,-z,noexecstack -Wl,--gc-sections -Wl,-Bsymbolic-functions \
            -Wl,--dynamic-list="$root/user/libc.dynlist" -Wl,--dynamic-list-data \
            -Wl,--whole-archive "$espix_pic" "$split/libc-so.a" -Wl,--no-whole-archive \
            "$split/libgcc-pic.a" -Wl,--exclude-libs,libgcc-pic.a -Wl,-z,defs \
            -o "$split/libc.so.tmp" > "$split/link.log" 2>&1; then
        cat "$split/link.log" >&2
        exit 1
    fi
    # Shared pages are rewritten once for every process: libc.so has no AMOs, and no text relocations.
    if "$bin/${tool}objdump" -d "$split/libc.so.tmp" | grep -qE '[[:space:]]amo[a-z]+\.[wd]'; then
        echo "build-libc: libc.so has AMO instructions:" >&2
        "$bin/${tool}objdump" -d "$split/libc.so.tmp" | grep -E '[[:space:]]amo[a-z]+\.[wd]' >&2
        exit 1
    fi
    if "$bin/${tool}readelf" -d "$split/libc.so.tmp" | grep -q TEXTREL; then
        echo "build-libc: libc.so has text relocations" >&2
        exit 1
    fi
    mv -f "$split/libc.so.tmp" "$split/libc.so"
    "$bin/${tool}strip" --strip-all -o "$split/libc.so.staged" "$split/libc.so"
    # What apps bind to by name: a name gone is an ABI break, which needs a new SONAME.
    "$bin/${tool}nm" -D --defined-only "$split/libc.so" | awk '{print $NF}' | LC_ALL=C sort -u > "$split/libc.exports"
    if [[ $update_exports == yes || ! -f "$exports" ]]; then
        cp "$split/libc.exports" "$exports"
        echo "build-libc: recorded $(wc -l < "$exports" | tr -d ' ') exports in $exports"
    else
        gone=$(LC_ALL=C comm -23 "$exports" "$split/libc.exports")
        if [[ -n $gone ]]; then
            echo "build-libc: libc.so no longer exports what apps may bind to:" >&2
            echo "$gone" | sed 's/^/  /' >&2
            echo "build-libc: keep them, or give libc.so a new SONAME and run with --update-exports" >&2
            exit 1
        fi
    fi
fi

# The note an app carries: the ABI it is built for (espix_syscall.h) and, on the S3, the libc.so build it needs, none when static.
abi=$(sed -n 's/^#define ESPIX_ABI_VERSION \([0-9]*\).*/\1/p' "$root/components/espix_proc/include/espix_syscall.h")
[[ -n $abi ]] || { echo "build-libc: no ESPIX_ABI_VERSION in espix_syscall.h" >&2; exit 1; }
id=$("$bin/${tool}readelf" -n "$split/libc.so" | sed -n 's/.*Build ID: *\([0-9a-f]*\).*/\1/p')
[[ ${#id} == 40 ]] || { echo "build-libc: libc.so has no build ID" >&2; exit 1; }
note() {
    { printf '.section .note.espix,"a",@note\n.balign 4\n.4byte 6, 24, 1\n.asciz "espix"\n.balign 4\n.4byte %s\n' "$abi"
      printf '.byte %s\n' "$(echo "$1" | sed 's/../0x&,/g; s/,$//')"; } > "$split/$2.S"
    "$gcc" "${arch[@]}" -c "$split/$2.S" -o "$split/$2.o"
}
if [[ $target == esp32s3 ]]; then
    note "$id" abi-note
else
    note "$(printf '%040d' 0)" abi-note      # bound by name: any libc.so with the names it needs
fi
note "$(printf '%040d' 0)" abi-note-static

if [[ $target == esp32s3 ]]; then
    # Every name of its own prefixed, so none meets the kernel's libc; what it needs of an app's
    # process likewise, for libc_so.c to define; libgcc's helpers stay the kernel's. Then its
    # names and addresses, sorted, and which build it is.
    b="$split/libc-builtin"
    "$gcc" "${arch[@]}" -r -nostdlib -Wl,--whole-archive "$split/libc-shared.a" -Wl,--no-whole-archive -o "$b.o"
    "$bin/${tool}nm" "$b.o" | awk '$2 ~ /^[A-Z]$/ && $2 != "U" { print $3, "applibc_" $3 }
                                   $1 == "U" && $2 ~ /^(__errno|__retarget_lock_|__lock___)/ { print $2, "applibc_" $2 }
                                  ' | LC_ALL=C sort -u > "$b.names"
    "$bin/${tool}objcopy" --redefine-syms="$b.names" "$b.o"
    { printf '.section .rodata.espix_libc_builtin,"a"\n.balign 4\n.global espix_libc_builtin\nespix_libc_builtin:\n'
      "$bin/${tool}nm" -D --defined-only "$split/libc.so" | awk '$NF !~ /^(__bss_start|_edata|_end)$/ { print $NF }' | LC_ALL=C sort -u |
          awk '{ printf ".4byte .Ln%d, applibc_%s\n", NR, $1; n[NR] = $1 }
               END { print "espix_libc_builtin_end:\n.global espix_libc_builtin_end\n.global espix_libc_builtin_id\nespix_libc_builtin_id:"
                     for (i = 1; i <= NR; i++) names = names sprintf(".Ln%d: .asciz \"%s\"\n", i, n[i]); printf "@ID@\n%s", names }' |
          sed "s/^@ID@$/.byte $(echo "$id" | sed 's/../0x&,/g; s/,$//')/"; } > "$b.table.S"
    "$gcc" "${arch[@]}" -c "$b.table.S" -o "$b.table.o"
    rm -f "$b.a"
    "$bin/${tool}ar" rcs "$b.a" "$b.o" "$b.table.o"
    rm -f "$b.o" "$b.table.o"
fi
echo "build-libc: $target -> $split/libc.so ($("$bin/${tool}size" "$split/libc.so" | awk 'NR==2 {print $1}') bytes of code, build $id)"
