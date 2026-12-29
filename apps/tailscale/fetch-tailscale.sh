#!/usr/bin/env bash
#
# Fetch what Tailscale is built from, pinned: tailscale-embedded, with patches/ applied, and the kernel's
# to the Monocypher in it, and cJSON.
# Mbed TLS is ESP-IDF's own copy, the kernel's. A checkout that already matches does nothing.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tp="$here/third_party"
mkdir -p "$tp"

REPO="https://github.com/mlevit/tailscale-embedded.git"
REV="03f3f82aceb5f7d718be04b68531807b24aceabe"
CJSON_REPO="https://github.com/DaveGamble/cJSON.git"
CJSON_REV="c859b25da02955fef659d658b8f324b5cde87be3"      # v1.7.19

# checkout NAME REPO REV [PATCH...]: swapped in once whole, so an interrupted fetch never looks finished.
checkout()
{
    local name=$1 repo=$2 rev=$3
    shift 3
    local want
    want="$rev $(cat /dev/null "$@" | git hash-object --stdin)"
    if [ "$(cat "$tp/$name/.espix-stamp" 2>/dev/null || true)" = "$want" ]; then
        return 0
    fi
    echo "tailscale: fetching $name ${rev:0:12}..."
    local work
    work="$(mktemp -d "$tp/.$name.XXXXXX")"
    git -C "$work" init -q
    git -C "$work" fetch -q --depth 1 "$repo" "$rev"
    git -C "$work" -c advice.detachedHead=false checkout -q "$rev"
    local p
    for p in "$@"; do
        case "$p" in
            */components/monocypher/*) git -C "$work" apply --whitespace=nowarn --directory=third_party/monocypher "$p" ;;
            *) git -C "$work" apply --whitespace=nowarn "$p" ;;
        esac
    done
    echo "$want" > "$work/.espix-stamp"
    rm -rf "${tp:?}/$name"
    mv "$work" "$tp/$name"
}

checkout tailscale-embedded "$REPO" "$REV" "$here"/patches/*.patch "$here"/../../components/monocypher/patches/*.patch
checkout cJSON "$CJSON_REPO" "$CJSON_REV"
