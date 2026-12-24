#!/usr/bin/env bash
#
# Fetch SQLite's amalgamation, pinned: the library as one C file, and its shell.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tp="$here/third_party"

VER="3.55.0"
URL="https://sqlite.org/2026/sqlite-amalgamation-3550000.zip"
SHA="c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782"     # its published SHA3-256 checked too
DIR="$tp/sqlite-$VER"

if [ -f "$DIR/sqlite3.c" ]; then
    exit 0
fi

mkdir -p "$DIR"
echo "sqlite: fetching $VER..."
curl -fsSL -o "$tp/sqlite.zip" "$URL"
if command -v sha256sum >/dev/null 2>&1; then
    echo "$SHA  $tp/sqlite.zip" | sha256sum -c -
else
    echo "$SHA  $tp/sqlite.zip" | shasum -a 256 -c -
fi
unzip -q -o -j "$tp/sqlite.zip" '*/sqlite3.c' '*/sqlite3.h' '*/shell.c' -d "$DIR"
rm "$tp/sqlite.zip"
echo "sqlite: $VER in $DIR"
