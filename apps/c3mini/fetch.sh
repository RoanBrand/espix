#!/usr/bin/env bash
#
# Fetch the watch UI this app builds: fbiego/esp32-c3-mini (MIT), at the commit it
# was built and tested against, into third_party/. Not vendored; a fetch whose pin
# already matches does nothing. Run by CMakeLists.txt before anything is compiled.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tp="$here/third_party"
REV="12ba33ee1f96c2888bab3f0d8b8a60254641d54d"
SHA256="4deaf70334cb819f897df96b76912bec9b181a71e16382bcb94424d427ec8a90"
URL="https://codeload.github.com/fbiego/esp32-c3-mini/tar.gz/$REV"

stamp="$tp/esp32-c3-mini.rev"
[ "$(cat "$stamp" 2>/dev/null || true)" = "$REV" ] && exit 0

mkdir -p "$tp"
tgz="$tp/esp32-c3-mini.tar.gz"
echo "c3mini: fetching esp32-c3-mini $REV..."
curl -sSfL -o "$tgz" "$URL"
got=$( (shasum -a 256 "$tgz" 2>/dev/null || sha256sum "$tgz") | cut -d' ' -f1)
[ "$got" = "$SHA256" ] || { echo "c3mini: $tgz is $got, not $SHA256" >&2; exit 1; }
rm -rf "$tp/esp32-c3-mini"
mkdir -p "$tp/esp32-c3-mini"
tar xzf "$tgz" -C "$tp/esp32-c3-mini" --strip-components=1
rm -f "$tgz"
echo "$REV" > "$stamp"
