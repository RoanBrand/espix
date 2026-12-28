#!/usr/bin/env bash
#
# hello/, the smallest Go program. tools/build-apps.sh calls it so: ./build.sh [esp32s31] [out]
#
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
target="${1:-esp32s31}"
[ "$target" = esp32s31 ] || { echo "tinygo: no target $target (esp32s31)" >&2; exit 1; }
out="${2:-$here/build-$target/tinygo.staged}"
cd "$here"
./tinygo.sh build -o "$here/build-$target/hello" ./hello
"$root/tools/espix-cc" --target="$target" --strip "$here/build-$target/hello" "$out"
echo "tinygo: $out ($(wc -c < "$out" | tr -d ' ') bytes)"
