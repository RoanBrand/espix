#!/usr/bin/env bash
#
# Fetch MicroPython's sources at a release's tag, and the libraries of its own that the
# build takes modules from, all pinned. Not vendored: this script is the only place the
# tree names the versions. The release's own archive is 160 MB, with every port's libraries.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tp="$here/third_party"
mkdir -p "$tp"

sha_check()
{
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum -c -
    else
        shasum -a 256 -c -
    fi
}

# get <github repository> <ref> <sha256> <directory>
get()
{
    local name="${1##*/}" dir="$tp/$4"
    local tar="$tp/$name-${2##*/}.tar.gz"
    if [ -f "$dir/.espix-version" ] && [ "$(cat "$dir/.espix-version")" = "$2" ]; then
        return
    fi
    if [ ! -f "$tar" ] || ! echo "$3  $tar" | sha_check >/dev/null 2>&1; then
        echo "micropython: fetching $name ${2##*/}..."
        curl -fsSL -o "$tar" "https://codeload.github.com/$1/tar.gz/$2"
    fi
    echo "$3  $tar" | sha_check
    rm -rf "$dir"
    mkdir -p "$dir"
    tar xzf "$tar" -C "$dir" --strip-components=1
    echo "$2" > "$dir/.espix-version"
}

get micropython/micropython refs/tags/v1.29.0 \
    8072f6ad42c0e3bbfca88ed09bf8f1106ce207a39129af920f70081b8f2fe286 micropython
get micropython/micropython-lib refs/tags/v1.29.0 \
    e703a541c7b06274ca0de2963be6c7460f49dd944f3cd732fcfba4852cb790eb micropython-lib
