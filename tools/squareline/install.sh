#!/bin/sh
# Install espix as a SquareLine Studio board, so the new-project wizard offers it:
#   tools/squareline/install.sh [boards dir]      (default ~/SquareLine/boards)
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
boards=${1:-$HOME/SquareLine/boards}

# SquareLine finds a board at <group>/<name>_v<version>/, named as the files inside it.
version=$(sed -n 's/.*"version": *"v\([0-9.]*\)".*/\1/p' "$here/espix.slb")
dest="$boards/espix/espix_v$(echo "$version" | tr . _)"

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp -R "$here/template" "$work/__ui_project_name__"
# A new project builds against this checkout unless ESPIX_ROOT says otherwise.
for f in CMakeLists.txt README.md; do
    sed "s|@ESPIX_ROOT@|$root|g" "$here/template/$f" > "$work/__ui_project_name__/$f"
done
(cd "$work" && zip -qrX espix.zip __ui_project_name__)

mkdir -p "$dest"
cp "$here/espix.slb" "$here/espix.png" "$work/espix.zip" "$dest/"
echo "installed in $dest"
echo "restart SquareLine Studio, then Create > espix"
