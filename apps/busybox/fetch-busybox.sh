#!/usr/bin/env bash
#
# Fetch BusyBox's release tarball, pinned. Not vendored: this script is the only
# place the tree names the version, and a checkout whose pin already matches
# does nothing.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tp="$here/third_party"
mkdir -p "$tp"

VER="1.38.0"
SHA="34f9ea6ff8636f2c9241153b9114eefa9e65674a45318ae1ef95bb5f31c53bb2"
TAR="$tp/busybox-$VER.tar.bz2"
DIR="$tp/busybox"

if [ -f "$DIR/.espix-version" ] && [ "$(cat "$DIR/.espix-version")" = "$VER" ]; then
    exit 0
fi

sha_check()
{
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum -c -
    else
        shasum -a 256 -c -
    fi
}

if [ ! -f "$TAR" ] || ! echo "$SHA  $TAR" | sha_check >/dev/null 2>&1; then
    echo "busybox: fetching $VER..."
    curl -fsSL -o "$TAR" "https://busybox.net/downloads/busybox-$VER.tar.bz2"
fi
echo "$SHA  $TAR" | sha_check

rm -rf "$DIR"
mkdir -p "$DIR"
tar xjf "$TAR" -C "$DIR" --strip-components=1
echo "$VER" > "$DIR/.espix-version"
echo "busybox: $VER in $DIR"
