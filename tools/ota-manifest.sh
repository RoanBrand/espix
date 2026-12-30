#!/usr/bin/env bash
#
# Write <build>/espix-ota.json, one board's entry in the manifest a release
# publishes next to its images.
#
#   tools/ota-manifest.sh <release-asset-base-url> [build-dir]
#
# e.g.
#   tools/ota-manifest.sh https://github.com/RoanBrand/espix/releases/download/v0.3.1
#
# The board ("s3-r8", "s3-nopsram", "s31") is read from the image's own generated header, so it
# is the board the binary was actually built for -- target and PSRAM mode -- and
# the manifest, the asset name and the URL the device asks for all agree without
# anyone keeping a list. release.sh merges the per-board files into the one
# espix-ota.json a release carries (tools/ota-merge.py); this writes only its own.
#
# The build id is the same content hash the device reports as "uname -v", read
# straight out of the app descriptor in espix.bin -- the first nine hex digits of
# app_elf_sha256 at offset 0xB0. No toolchain and no second build, and it cannot
# disagree with what the running image will say about itself.
#
# The version is version.txt, which is also what ESP-IDF puts in the descriptor.

set -u

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    sed -n '3,7p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
fi

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"
. "$root/tests/lib/portable.sh"   # espix_sha256, for either spelling

if [ "$#" -eq 2 ]; then
    build="$2"
else
    # The active target's build directory, the same one tools/idf.sh uses.
    eval "$(cd "$root" && tools/idf.sh --env 2>/dev/null)" 2>/dev/null || true
    build="${ESPIX_BUILD:-$root/build}"
fi
bin="$build/espix.bin"

if [ ! -f "$bin" ]; then
    printf 'ota-manifest: %s does not exist; build first\n' "$bin" >&2
    exit 1
fi

header="$build/esp-idf/espix_kernel/espix_version.h"
sdkconfig_h="$build/config/sdkconfig.h"
if [ ! -f "$header" ]; then
    printf 'ota-manifest: %s not found; build first\n' "$header" >&2
    exit 1
fi

board=$(sed -n 's/^#define ESPIX_BOARD "\(.*\)"$/\1/p' "$header" | head -1)
chip=$(sed -n 's/^#define CONFIG_IDF_TARGET "\(.*\)"$/\1/p' "$sdkconfig_h" | head -1)
if [ -z "$board" ]; then
    printf 'ota-manifest: no ESPIX_BOARD in %s\n' "$header" >&2
    exit 1
fi

ver=$(tr -d ' \t\r\n' < "$root/version.txt")
sha=$(dd if="$bin" bs=1 skip=176 count=32 2>/dev/null |
      od -An -tx1 -v | tr -d ' \n' | cut -c1-9)

if [ -z "$ver" ] || [ -z "$sha" ]; then
    printf 'ota-manifest: could not read version.txt or the app descriptor\n' >&2
    exit 1
fi

model=$(printf '%s' "$board" | sed 's/-r[0-9]*$//')
size=$(wc -c < "$bin" | tr -d ' ')

# What a board downloads: the image, or without PSRAM the gzip file release.sh made of it.
file="$bin"
name="espix-$model-ota.bin"
packed=""
if ! grep -q '^#define CONFIG_SPIRAM 1' "$sdkconfig_h"; then
    name="$name.gz"
    file="$build/$name"
    [ -f "$file" ] || { printf 'ota-manifest: no %s; gzip -9n %s into it\n' "$file" "$bin" >&2; exit 1; }
    packed='
      "packed": "'"$(wc -c < "$file" | tr -d ' ')"'",'
fi
img_sha="$(espix_sha256 "$file")"

# The kernel slot of this build's own layout, which a board with a smaller one is given.
csv=$(sed -n 's/^#define CONFIG_PARTITION_TABLE_CUSTOM_FILENAME "\(.*\)"$/\1/p' "$sdkconfig_h")
slot=$(($(awk -F, '$1 == "ota_1" { gsub(/ /, "", $5); print $5 }' "$root/$csv")))

# Boards flashed before 0.5.0 have a 3.5 MB slot. 0.5.1 is the first that can make it larger,
# so a kernel that needs that goes by way of it.
min=""
if [ "$size" -gt $((0x380000)) ]; then
    min='
      "min_version": "0.5.1",
      "via": "'"${1%/*}/v0.5.1/espix-ota.json"'",'
fi

# What /bin and /lib should hold (tools/ota-files.py), when the release packed it.
files=""
if [ -f "$build/espix-$model-files.txt" ]; then
    files=',
      "files": "'"$1/espix-$model-files.txt"'",
      "files_sha256": "'"$(espix_sha256 "$build/espix-$model-files.txt")"'"'
fi

out="$build/espix-ota.json"
cat > "$out" <<EOF
{
  "format": 1,
  "boards": {
    "$board": {
      "version": "$ver",
      "build": "$sha",
      "sha256": "$img_sha",
      "chip": "$chip",$min
      "size": "$size",$packed
      "slot": "$slot",
      "url": "$1/$name"$files
    }
  }
}
EOF

printf 'ota-manifest: %s\n' "$out"
cat "$out"
