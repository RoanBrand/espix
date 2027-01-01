#!/usr/bin/env bash
#
# Makes the packages and the signed sources that suites/85-pkg.sh uses; what it makes is committed.
# Needs Debian's dpkg-dev, minisign and python3:
#   docker run --rm -v "$PWD":/w -w /w debian:stable-slim sh -c 'apt-get update && apt-get install -y dpkg-dev minisign python3 && ./make.sh'
#
# one/ and two/ have version 1 and 2 of a package of text files, wrong/ is two/ signed by somebody else.
# evil.deb wants to write outside of where a package may.
#
set -euo pipefail
cd "$(dirname "$0")"
export SOURCE_DATE_EPOCH=0
work=$(mktemp -d)
trap 'rm -r "$work"' EXIT

minisign -G -W -f -p key.pub -s "$work/key" > /dev/null
minisign -G -W -f -p "$work/other.pub" -s "$work/other" > /dev/null

site() {    # <folder> <version> <time> <key>
    local root=$work/$1
    rm -rf "$1"
    mkdir -p "$root/DEBIAN" "$root/etc" "$root/usr/share/t-pkg/v$2" "$1/pool"
    printf 'Package: t-pkg\nVersion: %s-1\nArchitecture: all\nMaintainer: espix\nDescription: files for a test\n' "$2" > "$root/DEBIAN/control"
    echo "version $2" > "$root/usr/share/t-pkg/version"
    echo "only in $2" > "$root/usr/share/t-pkg/v$2/file"
    echo "setting = $2" > "$root/etc/t-pkg.conf"
    ln -s version "$root/usr/share/t-pkg/link"
    dpkg-deb --root-owner-group -Zgzip --build "$root" "$1/pool/t-pkg_$2-1_all.deb" > /dev/null
    (cd "$1" && dpkg-scanpackages pool 2> /dev/null | gzip -9n > Packages.gz)
    minisign -S -s "$work/$4" -t "timestamp:$3" -m "$1/Packages.gz" > /dev/null
}
site one 1 1000 key
site two 2 2000 key
site wrong 2 3000 other

python3 - <<'PY'
import io, tarfile

def tar(files):
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w:gz", format=tarfile.GNU_FORMAT) as t:
        for name, text in files:
            e = tarfile.TarInfo(name)
            e.size = len(text)
            t.addfile(e, io.BytesIO(text))
    return out.getvalue()

control = b"Package: t-evil\nVersion: 1-1\nArchitecture: all\nDescription: x\n"
with open("evil.deb", "wb") as f:
    f.write(b"!<arch>\n")
    for name, data in (("debian-binary", b"2.0\n"), ("control.tar.gz", tar([("./control", control)])),
                       ("data.tar.gz", tar([("./usr/share/t-evil", b"fine"), ("./usr/../../etc/t-evil", b"not fine")]))):
        f.write(f"{name:<16}{0:<12}{0:<6}{0:<6}{100644:<8}{len(data):<10}`\n".encode() + data + b"\n" * (len(data) % 2))
PY
ls -lR one two wrong evil.deb key.pub
