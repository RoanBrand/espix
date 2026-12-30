#!/usr/bin/env bash
#
# Cut one release that serves every target, in one command.
#
#   make release-all
#   tools/release-all.sh [--dry-run] [--prerelease]
#
# release.sh builds and publishes one board per run; running it for each means
# the last run's merged manifest and notes cover all of them. This loops the
# targets, and the boards of them that have a release of their own, in
# RELEASE_TARGETS.
set -eu

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"

# Every buildable target. The P4 is planned, so it is not here. A board's files
# go into its target's tar, so it comes after it.
targets="${RELEASE_TARGETS:-esp32s3 esp32s3-nopsram esp32s31}"

# A target's manifest from an earlier build would be published with the first one.
for t in $targets; do
    rm -f "$root/build-$t/espix-ota.json"
done

for t in $targets; do
    printf 'release-all: %s\n' "$t"
    board=default
    [ -f "$root/boards/$t.conf" ] && board="$t"
    ESPIX_TARGET="${t%%-*}" ESPIX_BOARD="$board" "$root/tools/release.sh" "$@"
done

# The browser installer serves copies of the newest full release.
case " $* " in
    *" --dry-run "* | *" --prerelease "*) ;;
    *) "$root/tools/release.sh" --installer ;;
esac
