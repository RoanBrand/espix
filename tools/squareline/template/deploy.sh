#!/bin/sh
# Build, copy the app to a board and add it to the start menu, in one sftp login:
#   sh deploy.sh esp@192.168.1.50 [esp32s31|esp32s3]     (or an ssh alias: sh deploy.sh s3 esp32s3)
set -e
cd "$(dirname "$0")"
dest=${1:?usage: sh deploy.sh user@host|alias [esp32s31|esp32s3]}
target=${2:-esp32s31}
user=${dest%%@*}
# An alias names its user in ~/.ssh/config; ssh -G reads it without connecting.
[ "$user" = "$dest" ] && user=$(ssh -G "$dest" 2>/dev/null | sed -n 's/^user //p')
if [ -z "$user" ]; then
    echo "deploy.sh: no user for $dest; give it as user@host" >&2
    exit 2
fi

sh build.sh "$target"
build=build-$target
name=$(sed -n 's/^name=//p' "$build/app.env")
title=$(sed -n 's/^title=//p' "$build/app.env")
home=/home/$user
[ "$user" = root ] && home=    # root's home is /

cat > "$build/$name.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=$title
Exec=$home/.local/bin/$name
Icon=app-window
Terminal=false
EOF

# A leading '-' lets a mkdir fail when the directory is already there.
cat > "$build/deploy.sftp" <<EOF
-mkdir .local
-mkdir .local/bin
-mkdir .local/share
-mkdir .local/share/applications
put $build/$name .local/bin/$name
chmod 755 .local/bin/$name
put $build/$name.desktop .local/share/applications/$name.desktop
EOF
# BatchMode=no, or sftp -b refuses a password.
sftp -o BatchMode=no -b "$build/deploy.sftp" "$dest"
echo "$title is in the start menu, under Applications"
