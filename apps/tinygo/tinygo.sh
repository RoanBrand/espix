#!/usr/bin/env bash
#
# TinyGo for espix: the official release, with a target of ours and the system calls it lacks.
#
#   ./tinygo.sh build -o hello ./hello      any of tinygo's own commands and flags; -target is filled in
#
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
target=esp32s31
build="$here/build-$target"

"$here/fetch-tinygo.sh"
release="$here/third_party/tinygo"
"$root/tools/espix-cc" --target=$target --build-lib > /dev/null
"$root/tools/build-libc.sh" $target > /dev/null

# A folder of links to another, but for the names given, which stay out.
links() {
    local from=$1 to=$2 f n
    shift 2
    mkdir -p "$to"
    for f in "$from"/*; do
        n=${f##*/}
        case " $* " in *" $n "*) ;; *) ln -sfn "$f" "$to/$n" ;; esac
    done
}

goroot="$(go env GOROOT)"
stamp="$goroot $(cat "$goroot/VERSION") $(cat "$here/tinygo.sh" "$here"/*.go "$here"/*.c "$here"/*.patch "$release/.espix-version" | cksum)"
if [ "$(cat "$build/stamp" 2>/dev/null)" != "$stamp" ]; then
    rm -rf "$build"
    # Go's own library, but for package syscall: its calls go to syscall.c.
    links "$goroot" "$build/go" src
    cp -R "$goroot/src" "$build/go/src"
    rm -f "$build"/go/src/syscall/*.*
    for f in "$goroot"/src/syscall/*.go; do
        case "$f" in *_test.go) continue ;; esac
        sed -E -e '/^func /!s/(^|[^A-Za-z0-9_."])(Raw)?Syscall6\(/\1Espix6(/g' \
               -e '/^func /!s/(^|[^A-Za-z0-9_."])(Raw)?Syscall\(/\1Espix3(/g' \
               -e '/^func /!s/(^|[^A-Za-z0-9_."])rawSyscallNoError\(/\1espixNoError(/g' \
               -e '/^func (seek|rawSyscallNoError)\(/d' -e '/^\/\/go:linkname seek/d' \
               "$f" > "$build/go/src/syscall/${f##*/}"
    done
    cp "$here/syscall_espix.go" "$build/go/src/syscall/"
    # TinyGo's, with syscall.c beside its own C sources and our target.
    links "$release" "$build/tinygo" src targets
    mkdir -p "$build/tinygo/targets" "$build/tinygo/src/espix"
    for f in "$release"/src/*; do
        case "$f" in */device) links "$f" "$build/tinygo/src/device" ;; *) cp -R "$f" "$build/tinygo/src/" ;; esac
    done
    cp "$here/syscall.c" "$build/tinygo/src/espix/"
    patch -s -p1 -d "$build/tinygo" < "$here/tinygo.patch"
    # The raw calls outside package syscall.
    for f in "$build"/tinygo/src/os/*.go "$build"/tinygo/src/internal/syscall/unix/*.go "$build"/go/src/internal/syscall/unix/*.go; do
        if grep -qE 'syscall\.(Raw)?Syscall6?\(' "$f"; then
            sed -E -e 's/syscall\.(Raw)?Syscall6\(/syscall.Espix6(/g' -e 's/syscall\.(Raw)?Syscall\(/syscall.Espix3(/g' "$f" > "$build/tmp"
            mv "$build/tmp" "$f"
        fi
    done
    libc="$root/build-libc-$target"
    cat > "$build/tinygo/targets/espix-$target.json" <<JSON
{
    "llvm-target": "riscv32-unknown-none-elf",
    "cpu": "generic-rv32",
    "target-abi": "ilp32f",
    "arch": "rv32imfc_zicsr_zifencei_zalrsc_zcb",
    "features": "+m,+f,+c,+zicsr,+zifencei,+zalrsc,+zcb,+relax",
    "goos": "linux",
    "goarch": "arm",
    "build-tags": ["linux", "arm", "espix"],
    "gc": "precise",
    "scheduler": "threads",
    "default-stack-size": 65536,
    "linker": "ld.lld",
    "rtlib": "compiler-rt",
    "relocation-model": "pic",
    "cflags": [
$("$root/tools/espix-cc" --target=$target --cflags | sed 's/.*/        "&",/')
        "-D__linux__=1", "-DSYS_futex=SYS_futex_time64", "-DESPIX_UMODE_APP=1", "-ftls-model=local-exec",
        "-ffunction-sections", "-fdata-sections", "-fno-unwind-tables", "-fno-asynchronous-unwind-tables"
    ],
    "ldflags": [
        "-melf32lriscv", "--gc-sections", "--no-dynamic-linker", "-znow", "-znoexecstack", "--hash-style=gnu",
        "$root/user/build/crt0.o", "$root/user/build/crt1.o", "-L$libc/split", "-lc", "$libc/split/abi-note.o"
    ],
    "extra-files": [
        "src/internal/futex/futex_linux.c", "src/internal/task/task_threads.c", "src/runtime/runtime_unix.c",
        "src/runtime/signal.c", "src/runtime/asm_riscv.S", "src/espix/syscall.c"
    ]
}
JSON
    printf '%s\n' "$stamp" > "$build/stamp"
fi

export GOROOT="$build/go" TINYGOROOT="$build/tinygo" GOCACHE="$build/cache" GOTOOLCHAIN=local
case "${1:-}" in
build|test|list) cmd=$1; shift; exec "$release/bin/tinygo" "$cmd" -target="$build/tinygo/targets/espix-$target.json" "$@" ;;
*) exec "$release/bin/tinygo" "$@" ;;
esac
