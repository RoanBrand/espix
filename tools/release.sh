#!/usr/bin/env bash
#
# Cut (or refresh) a release: tag v<version.txt>, build it, and publish the
# kernel, the OTA manifest, the loader and one-file flash images to GitHub.
#
#   make release
#   tools/release.sh --dry-run      # everything except push, gh and the tag
#   tools/release.sh --prerelease   # published, but no board is offered it
#   tools/release.sh --promote      # that pre-release, as it is, for every board
#   tools/release.sh --installer    # the browser installer, from the latest release
#
# The tag is made *before* the build because espix calls a build a release only
# when the built commit is exactly tagged and clean (espix_kernel's CMakeLists).
# If the tag already points at HEAD, the release is refreshed instead of
# recreated -- which is how a new board joins an existing version without moving
# the version or disturbing devices already on it. Bump version.txt when the
# kernel changes; leave it alone when only a board is added.
#
# gh does the GitHub side and is already authenticated.

set -eu

# A profile is a development build by construction -- SystemView hooks every
# task switch -- so a release must never be one, however ESPIX_PROFILE got set.
if [ -n "${ESPIX_PROFILE:-}" ]; then
    printf 'release: ESPIX_PROFILE=%s is set; a release is the normal build\n' \
           "$ESPIX_PROFILE" >&2
    exit 1
fi

dry=0
pre=0
promote=0
installer=0
for a in "$@"; do
    case "$a" in
        --dry-run) dry=1 ;;
        --prerelease) pre=1 ;;
        --promote) promote=1 ;;
        --installer) installer=1 ;;
        *) printf 'release: unknown option %s\n' "$a" >&2; exit 1 ;;
    esac
done

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"

die() { printf 'release: %s\n' "$*" >&2; exit 1; }

ver=$(tr -d ' \t\r\n' < "$root/version.txt")
[ -n "$ver" ] || die "version.txt is empty"
tag="v$ver"

remote=$(git -C "$root" remote get-url origin 2>/dev/null) \
    || die "no origin remote"
slug=$(printf '%s' "$remote" |
       sed -e 's#^git@github.com:##' -e 's#^https://github.com/##' -e 's#\.git$##')
case "$slug" in
    */*) ;;
    *) die "cannot parse a github owner/repo from '$remote'" ;;
esac

# The browser installer serves copies of the latest full release's images.
refresh_installer() {
    if gh workflow run pages.yml --repo "$slug"; then
        printf 'release: the browser installer is being refreshed\n'
    else
        printf 'release: could not refresh the browser installer; start "Browser installer" under Actions\n' >&2
    fi
}
if [ "$installer" = 1 ]; then
    refresh_installer
    exit 0
fi

# "true" for a pre-release, "false" for a full release, empty when there is none.
published=$(gh release view "$tag" --repo "$slug" --json isPrerelease \
            -q .isPrerelease 2>/dev/null || true)

if [ "$promote" = 1 ]; then
    [ "$published" = true ] || die "$tag is not a pre-release on GitHub"
    [ "$dry" = 0 ] || { printf 'release: dry run; would promote %s\n' "$tag"; exit 0; }
    gh release edit "$tag" --repo "$slug" --prerelease=false --latest
    printf 'release: every board is offered %s now\n' "$tag"
    refresh_installer
    exit 0
fi
if [ "$pre" = 1 ] && [ "$published" = false ]; then
    die "$tag is released already; bump version.txt for a pre-release"
fi

# A release is cut for whichever target and board tools/espix has selected: each
# has its own build directory and sdkconfig, so nothing is shared but the tag.
# Run it once for each to publish several boards under one version.
eval "$(tools/idf.sh --env)"
build="$ESPIX_BUILD"
sdkconfig="$ESPIX_SDKCONFIG"
loader_build="$ESPIX_LOADER_BUILD"
printf 'release: target %s\n' "$ESPIX_TARGET"

dirty=$(git -C "$root" status --porcelain)
if [ -n "$dirty" ]; then
    printf 'release: working tree is dirty; commit first -- a release is the tagged commit:\n' >&2
    printf '%s\n' "$dirty" >&2
    exit 1
fi

# A tag for this version either does not exist yet (a new release) or points at
# HEAD (adding a board to one). Anything else means version.txt was not bumped.
created=0
if git -C "$root" rev-parse -q --verify "refs/tags/$tag" >/dev/null; then
    [ "$(git -C "$root" rev-parse "$tag^{commit}")" = \
      "$(git -C "$root" rev-parse HEAD)" ] \
        || die "tag $tag points at another commit; bump version.txt"
    printf 'release: refreshing %s\n' "$tag"
else
    printf 'release: tagging %s\n' "$tag"
    git -C "$root" tag -a "$tag" -m "espix $ver"
    created=1
fi
trap 'if [ "$created" = 1 ]; then
          git -C "$root" tag -d "$tag" >/dev/null 2>&1 || true
      fi' ERR

# Reconfigure, not merely build: the release flag is decided when CMake runs, so
# a build directory configured before the tag existed would still say "dev".
printf 'release: building the kernel and loader\n'
( cd "$root" && tools/idf.sh reconfigure >/dev/null && tools/idf.sh build )
( cd "$root" && tools/idf.sh -C loader build >/dev/null )

header="$build/esp-idf/espix_kernel/espix_version.h"
board=$(sed -n 's/^#define ESPIX_BOARD "\(.*\)"$/\1/p' "$header" | head -1)
[ -n "$board" ] || die "no ESPIX_BOARD in $header; did the build fail?"
# What its files are called: the target, and what sets the board apart but for the PSRAM's size.
model=$(printf '%s' "$board" | sed 's/-r[0-9]*$//')
kmodel=$(sed -n 's/^#define CONFIG_IDF_TARGET "\(.*\)"$/\1/p' "$build/config/sdkconfig.h" | head -1)

# The S31 reserves its first two flash sectors, so its bootloader lands at
# 0x2000 in a merged image too; the image is still written at offset 0.
boot_off=0x0
[ "$kmodel" = esp32s31 ] && boot_off=0x2000
printf 'release: board %s\n' "$board"

# Assets are filed by board and target, so a release can hold several without
# the names colliding. The loader is per target, not per board: it is built
# without PSRAM and goes by the table it finds, so one serves every S3 module.
img="$build/espix-$model-ota.bin"
if grep -q '^#define CONFIG_SPIRAM 1' "$build/config/sdkconfig.h"; then
    cp "$build/espix.bin" "$img"
else
    # Such a board has no memory to pack its kernel, and 4 MB of flash no room for it otherwise.
    img="$img.gz"
    gzip -9nc "$build/espix.bin" > "$img"
fi

loader="$build/espix-loader-$model.bin"
cp "$loader_build/espix_loader.bin" "$loader"

# The rootfs a release carries is built from apps/ into a clean directory, never
# from the local fsroot/: that tree is a development convenience and may hold a
# test app or a personal wifi.conf, neither of which belongs in a release.
factory_root="$build/factory-fsroot"
rm -rf "$factory_root"
mkdir -p "$factory_root/bin"
# A board without PSRAM has the programs its list names, and their libc in the kernel. What it
# fetches is in the same tar as the target's other board's, which is packed first.
programs=""
into=""
if [ -n "${ESPIX_BOARD:-}" ] && [ -f "$root/boards/$ESPIX_BOARD.programs" ]; then
    programs=$(cat "$root/boards/$ESPIX_BOARD.programs")
    into="$root/build-$kmodel/espix-${model%%-*}-files.tar"
    [ -f "$into" ] || die "no $into; release $kmodel first"
fi
( cd "$root" && ESPIX_APPS_STAGE="$factory_root/bin" tools/build-apps.sh $programs >/dev/null )
if [ -n "$programs" ]; then
    rm -rf "$factory_root/lib"
fi

# Whose files these are. `upgrade` compares BUILD_ID with the running kernel's.
buildid=$(dd if="$build/espix.bin" bs=1 skip=176 count=32 2>/dev/null |
          od -An -tx1 -v | tr -d ' \n' | cut -c1-9)
mkdir -p "$factory_root/usr/lib"
cat > "$factory_root/usr/lib/os-release" <<EOF
NAME="espix"
ID=espix
PRETTY_NAME="espix $ver"
VERSION_ID=$ver
BUILD_ID=$buildid
HOME_URL="https://github.com/$slug"
EOF

printf 'release: packing the programs and libraries\n'
"$ESPIX_PYTHON" "$root/tools/ota-files.py" "$factory_root" "$loader" "$build/espix-$model" \
    "$("$root/tools/espix-cc" --target="$kmodel" --tool=readelf)" ${into:+"$into"}

printf 'release: writing the manifest\n'
( cd "$root" && tools/ota-manifest.sh \
    "https://github.com/$slug/releases/download/$tag" "$build" )
single="$build/espix-ota.json"
[ -f "$single" ] || die "no manifest was written"

# One release can hold several boards. Merge every target manifest already in
# the tree, rewriting each URL to this tag, so the published espix-ota.json
# serves every board without a second URL list to keep in sync. A target that
# was released earlier and not rebuilt still contributes its entry.
mkdir -p "$build/release"
manifest="$build/release/espix-ota.json"
"$ESPIX_PYTHON" "$root/tools/ota-merge.py" "$manifest" \
    "https://github.com/$slug/releases/download/$tag" \
    "$root"/build-*/espix-ota.json
[ -f "$manifest" ] || die "could not merge the manifests"

factory_fs="$build/factory-storage.bin"
( cd "$root" && tools/make-fs-image.sh "$factory_root" "$factory_fs" >/dev/null )

# The one-file flash image, offsets from the same partition table sdkconfig selects.
# It has a small filesystem (grown on first mount) with the stock apps, and rewrites
# storage: the factory image, not the one to flash over a live device.
csv=$(sed -n 's/^CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="\([^"]*\)"/\1/p' "$sdkconfig")
off_of() {
    awk -F, -v n="$1" '$1 == n { gsub(/ /, "", $4); print $4 }' "$root/$csv"
}
flashargs=$(head -1 "$build/flash_args")
fm=$(printf '%s' "$flashargs" | sed -n 's/.*--flash-mode \([a-z]*\).*/\1/p')
ff=$(printf '%s' "$flashargs" | sed -n 's/.*--flash-freq \([0-9a-z]*\).*/\1/p')
fs=$(printf '%s' "$flashargs" | sed -n 's/.*--flash-size \([0-9A-Za-z]*\).*/\1/p')

full="$build/espix-$model-full.bin"
merge() {
    out="$1"
    shift
    eval "$(cd "$root" && tools/idf.sh --env)"
    "$ESPIX_PYTHON" -m esptool --chip "$kmodel" merge-bin -o "$out" \
        --flash-mode "$fm" --flash-freq "$ff" --flash-size "$fs" "$@" >/dev/null
}
printf 'release: merging the flash image\n'
merge "$full" \
    "$boot_off" "$build/bootloader/bootloader.bin" \
    "0x8000" "$build/partition_table/partition-table.bin" \
    "$(off_of otadata)" "$build/ota_data_initial.bin" \
    "$(off_of ota_0)" "$loader" \
    "$(off_of ota_1)" "$build/espix.bin" \
    "$(off_of storage)" "$factory_fs"

notes="$build/release-notes.md"
# One set of notes for the whole release, generated from the merged manifest, so
# a later run that adds a board regenerates them to cover it (see the release
# edit below).
"$ESPIX_PYTHON" "$root/tools/release-notes.py" "$manifest" "$ver" \
    "$root/CHANGELOG.md" > "$notes"

trap - ERR

assets="$img $manifest $full ${into:-$build/espix-$model-files.tar} $build/espix-$model-files.txt"

if [ "$dry" = 1 ]; then
    printf 'release: dry run; would push %s and publish:\n' "$tag"
    for a in $assets; do printf '  %10s  %s\n' "$(wc -c < "$a")" "$a"; done
    printf 'release: notes:\n\n'
    cat "$notes"
    # The tag is what makes this a *release* build -- espix_kernel reads
    # `git describe --exact-match` plus a clean tree -- so a dry run cannot
    # skip making one. It can skip *keeping* it: a dry run leaves nothing
    # behind, including the tag it just made. A tag that was already there is
    # not ours to delete and stays.
    #
    # The build tree keeps the release build these files came from, which is
    # the point of a dry run -- but the tree itself says "dev" again now, so
    # reconfigure before building anything else from it.
    if [ "$created" = 1 ]; then
        git -C "$root" tag -d "$tag" >/dev/null
        printf '\nrelease: dry run; the tag %s it made has been removed again\n' "$tag"
    else
        printf '\nrelease: dry run; %s already existed and is untouched\n' "$tag"
    fi
    exit 0
fi

printf 'release: pushing %s\n' "$tag"
git -C "$root" push origin "$tag"

if [ -n "$published" ]; then
    printf 'release: adding to the existing release\n'
    # Regenerate the body too: a later run's merged manifest may cover boards the
    # first run did not, and upload alone leaves the notes describing one.
    gh release edit "$tag" --repo "$slug" --notes-file "$notes"
    gh release upload "$tag" --repo "$slug" --clobber $assets
else
    printf 'release: creating the GitHub release\n'
    kind=""
    if [ "$pre" = 1 ]; then
        kind=--prerelease
        published=true
    fi
    gh release create "$tag" --repo "$slug" --title "espix $ver" \
        --notes-file "$notes" $kind $assets
fi

if [ "$published" = true ]; then
    printf 'release: %s is up as a pre-release. To try it, set in a board'"'"'s /etc/espix.conf\n' "$tag"
    printf 'release:   ota.url=https://github.com/%s/releases/download/%s/espix-ota.json\n' \
        "$slug" "$tag"
    printf 'release: and run: sudo upgrade. Then, for every board: make release-promote\n'
else
    printf 'release: %s is up. Devices ask:\n' "$tag"
    printf 'release:   https://github.com/%s/releases/latest/download/espix-ota.json\n' \
        "$slug"
fi
