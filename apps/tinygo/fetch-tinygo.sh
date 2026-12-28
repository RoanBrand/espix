#!/usr/bin/env bash
#
# TinyGo's official release for this computer, into third_party/ (not in git). Needs Go (https://go.dev/dl/).
#
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
version=0.45.0
case "$(uname -s)-$(uname -m)" in
    Darwin-arm64)  host=darwin-arm64 sha256=3feb25a3f5c0a9f95351724bd587611ff80fba29a6e26100d777ff8fe5c513a7 ;;
    Darwin-x86_64) host=darwin-amd64 sha256=75b73c69374a6a71b2e21dedd5d244bb3a8c2fd680c3df2fa5c2576319501979 ;;
    Linux-x86_64)  host=linux-amd64  sha256=a8557e525b8b125b02ca52b6ece5ec3bd9bda8e6d9a04321a3b3a9c5c82bc8a8 ;;
    Linux-aarch64) host=linux-arm64  sha256=20884c786bd891a6dc7f195d9fd71ddf2a9554039a039d9d5b986667cfb81576 ;;
    *) echo "tinygo: no release named here for this computer: see https://github.com/tinygo-org/tinygo/releases" >&2; exit 1 ;;
esac
dest="$here/third_party/tinygo"
stamp="$version $host"
[ "$(cat "$dest/.espix-version" 2>/dev/null)" = "$stamp" ] && exit 0

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
curl -fsSL -o "$tmp/t.tar.gz" "https://github.com/tinygo-org/tinygo/releases/download/v$version/tinygo$version.$host.tar.gz"
echo "$sha256  $tmp/t.tar.gz" | shasum -a 256 -c - > /dev/null
tar -xzf "$tmp/t.tar.gz" -C "$tmp"
mkdir -p "$here/third_party"
rm -rf "$dest"
mv "$tmp/tinygo" "$dest"
printf '%s\n' "$stamp" > "$dest/.espix-version"
