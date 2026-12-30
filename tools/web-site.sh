#!/usr/bin/env bash
#
# Put the browser installer together in a directory: web/, the two libraries it
# uses, and the latest release's images. GitHub Pages serves the result, because
# a page cannot fetch a release's files from another site.
#
#   tools/web-site.sh <dir>
#   python3 -m http.server -d <dir>      # then open http://localhost:8000
set -euo pipefail

[ $# = 1 ] || { sed -n '3,9p' "$0" | sed 's/^# \{0,1\}//'; exit 1; }
root="$(cd "$(dirname "$0")/.." && pwd)"
repo="${ESPIX_REPO:-RoanBrand/espix}"
mkdir -p "$1/lib"
out="$(cd "$1" && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

# lib <package url> <sha256> <file in it> <name>...
lib() {
    curl -sfL "https://registry.npmjs.org/$1" -o "$tmp/lib.tgz"
    printf '%s  %s\n' "$2" "$tmp/lib.tgz" | shasum -a 256 -c - >/dev/null
    shift 2
    while [ $# -gt 0 ]; do
        tar -xzOf "$tmp/lib.tgz" "package/$1" > "$out/lib/$2"
        shift 2
    done
}

lib esptool-js/-/esptool-js-0.8.0.tgz \
    ee96f3a35bd8ac47e10cd8789c4060174c191620caa79a59694ffb456fa3c762 \
    bundle.js esptool.js LICENSE esptool.LICENSE
lib @xterm/xterm/-/xterm-5.5.0.tgz \
    bd954fa721872170188cc5d7e83e88db3c83c9a18a4e8d24c2783d26491f59d2 \
    lib/xterm.js xterm.js css/xterm.css xterm.css LICENSE xterm.LICENSE

cp "$root/web/index.html" "$root/web/install.js" "$out/"
tag=$(gh release view --repo "$repo" --json tagName -q .tagName)
gh release download "$tag" --repo "$repo" --pattern 'espix-*-full.bin' --pattern 'espix-*-ota.bin*' --dir "$out" --clobber
printf '%s\n' "${tag#v}" > "$out/version.txt"
printf 'web-site: %s in %s\n' "$tag" "$out"
