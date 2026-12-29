#!/usr/bin/env bash
#
# Build the test app and stage it where both delivery routes expect it.
#
# Separate from build-apps.sh on purpose: that one globs apps/*/ and stages into
# fsroot/bin, which would put a test binary into every rootfs image. This one
# builds exactly tests/app and stages to fsroot/home/esp/, the same path the
# suite scp's to -- so `make fs` and the suite's own copy land in one place
# rather than two.
#
# Staging under a home directory is not only tidiness: espix's ownership rule
# gives a file to the account whose home contains it, and its mode rule sees ELF
# magic, so the binary arrives esp:esp and 0755 with no chown, no chmod and no
# attribute data in the image at all.

set -eu

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
app="$root/tests/app"
stage_dir="$root/fsroot/home/esp"
stage="$stage_dir/testapp"
target="${IDF_TARGET:-${ESPIX_TARGET:-}}"
if [ -z "$target" ]; then
    target=$(head -n1 "$root/.espix/active" 2>/dev/null || true)
fi
target="${target:-esp32s3}"

mkdir -p "$stage_dir"
set -- "$app/testapp.c" "$app/linuxabi.c" "$app/locks.c" "$app/mapped.c" "$app/links.c" "$app/fifo.c" "$app/procfd.c" "$app/mounts.c" "$app/ifs.c" "$app/tun.c" "$app/netwait.c" "$app/sigs.c" "$app/unixsock.c" "$app/shm.c" "$app/sync.c" "$app/draw.c"

# A POSIX app, as every app is: U-mode on the S31, libespix's syscalls without an MMU on the S3.
"$root/tools/espix-cc" --target="$target" -Os -I"$root/components/espix_proc/include" -I"$root/components/espix_display/include" \
    -o "$app/testapp" "$@" > "$app/build-test-app.log" 2>&1 \
    || { echo "build-test-app: build failed; see $app/build-test-app.log" >&2; exit 1; }
"$root/tools/espix-cc" --target="$target" --strip "$app/testapp" "$stage"
echo "build-test-app: staged $(basename "$stage") ($(wc -c < "$stage" | tr -d ' ') bytes)"
# And with all of libc linked in, the path an app takes without /lib/libc.so.
"$root/tools/espix-cc" --target="$target" -static -Os -I"$root/components/espix_proc/include" -I"$root/components/espix_display/include" \
    -o "$app/testapp-static" "$@" >> "$app/build-test-app.log" 2>&1 \
    || { echo "build-test-app: -static build failed; see $app/build-test-app.log" >&2; exit 1; }
"$root/tools/espix-cc" --target="$target" --strip "$app/testapp-static" "$stage-static"
echo "build-test-app: staged $(basename "$stage")-static ($(wc -c < "$stage-static" | tr -d ' ') bytes)"
# And position-independent, where a chip loads one (the S31): relocated to 0x10000 at exec.
if [ "$target" = esp32s31 ]; then
    "$root/tools/espix-cc" --target="$target" -fPIE -pie -Os -I"$root/components/espix_proc/include" \
        -I"$root/components/espix_display/include" -o "$app/testapp-pie" "$@" >> "$app/build-test-app.log" 2>&1 \
        || { echo "build-test-app: PIE build failed; see $app/build-test-app.log" >&2; exit 1; }
    "$root/tools/espix-cc" --target="$target" --strip "$app/testapp-pie" "$stage-pie"
    echo "build-test-app: staged $(basename "$stage")-pie ($(wc -c < "$stage-pie" | tr -d ' ') bytes)"
fi
