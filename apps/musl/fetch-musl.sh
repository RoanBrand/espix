#!/usr/bin/env bash
#
# Fetch musl's release tarball, pinned, and apply the one patch the S31 needs. A
# checkout whose pin already matches does nothing.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tp="$here/third_party"
mkdir -p "$tp"

VER="1.2.5"
SHA="a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4"
TAR="$tp/musl-$VER.tar.gz"
DIR="$tp/musl"
PATCH="$here/riscv32-single-float.patch"

if [ "$(cat "$DIR/.espix-version" 2>/dev/null)" = "$VER" ] && [ ! "$PATCH" -nt "$DIR/.espix-version" ]; then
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
    echo "musl: fetching $VER..."
    curl -fsSL -o "$TAR" "https://musl.libc.org/releases/musl-$VER.tar.gz"
fi
echo "$SHA  $TAR" | sha_check

rm -rf "$DIR"
mkdir -p "$DIR"
tar xzf "$TAR" -C "$DIR" --strip-components=1
patch -s -p1 -d "$DIR" < "$PATCH"
echo "$VER" > "$DIR/.espix-version"
echo "musl: $VER in $DIR"
