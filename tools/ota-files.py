#!/usr/bin/env python3
"""Pack a release's programs, libraries and loader for `upgrade` to fetch from.

    tools/ota-files.py <rootfs-dir> <loader.bin> <out-prefix> <readelf> [<tar>]

Writes <out-prefix>-files.tar and its index, <out-prefix>-files.txt. With a <tar> of another
board's, the index is for that one: files it has already are used, and the others added to it.
A line of the
index is a file's SHA-256, its offset in the tar, size, mode, package and path. A
board takes the files of the packages it has (/bin/<package> exists) and of `base`;
a library is listed for every program that needs it. A program an app has beside its
own (apps/<name>/programs) belongs to the app's package.
"""
import hashlib
import os
import re
import subprocess
import sys
import tarfile
from pathlib import Path


def needed(readelf, path):
    out = subprocess.run([readelf, "-d", path], capture_output=True, text=True).stdout
    return re.findall(r"\(NEEDED\).*\[(.*)\]", out)


def owners():
    apps = Path(__file__).resolve().parent.parent / "apps"
    return {p: f.parent.name for f in apps.glob("*/programs") for p in f.read_text().split()}


def packages(rel, users, owner):
    name = os.path.basename(rel)
    if rel.startswith("bin/"):
        return [owner.get(name, name)]
    if name in users:
        return sorted(users[name])
    if re.match(r"(usr/share/applications|etc/apps|etc/systemd/system)/", rel):
        stem = os.path.splitext(name)[0]
        return [owner.get(stem, stem)]
    return ["base"]


def main():
    if len(sys.argv) not in (5, 6):
        sys.stderr.write(__doc__)
        return 2
    root, loader, prefix, readelf = sys.argv[1:5]
    shared = sys.argv[5] if len(sys.argv) == 6 else None

    files = []
    for top, dirs, names in os.walk(root):
        dirs.sort()
        for n in sorted(names):
            rel = os.path.relpath(os.path.join(top, n), root)
            # A user's home is theirs; dot files are the build's own stamps.
            if not n.startswith(".") and not rel.startswith("home/"):
                files.append(rel)

    owner = owners()
    users = {}
    for rel in files:
        if rel.startswith("bin/"):
            for lib in needed(readelf, os.path.join(root, rel)):
                if lib != "libc.so":
                    users.setdefault(lib, set()).update(packages(rel, {}, owner))

    # os-release says whose files these are, so it goes on last.
    last = "usr/lib/os-release"
    files.remove(last)
    entries = [(rel, os.path.join(root, rel)) for rel in files]
    entries += [("boot/loader.bin", loader), (last, os.path.join(root, last))]

    tar_path = shared or prefix + "-files.tar"
    have = {}
    if shared:
        with tarfile.open(tar_path) as tar:
            have = {hashlib.sha256(tar.extractfile(m).read()).hexdigest(): m for m in tar.getmembers()}

    def digest(src):
        return hashlib.sha256(Path(src).read_bytes()).hexdigest()

    with tarfile.open(tar_path, "a" if shared else "w", format=tarfile.USTAR_FORMAT) as tar:
        for rel, src in entries:
            if digest(src) in have:
                continue
            # A file the other board has another of is kept beside it, under this one's name.
            info = tarfile.TarInfo(rel if not shared else "%s/%s" % (os.path.basename(prefix), rel))
            info.size = os.path.getsize(src)
            info.mode = 0o755 if rel.startswith(("bin/", "lib/")) else 0o644
            info.uname = info.gname = "root"
            with open(src, "rb") as f:
                tar.addfile(info, f)

    with tarfile.open(tar_path) as tar, open(prefix + "-files.txt", "w") as index:
        at = {hashlib.sha256(tar.extractfile(m).read()).hexdigest(): m for m in tar.getmembers()}
        index.write("tar %s\n" % os.path.basename(tar_path))
        for rel, src in entries:
            m = at[digest(src)]
            for package in packages(rel, users, owner):
                index.write("%s %u %u %o %s /%s\n" % (digest(src), m.offset_data, m.size, m.mode, package, rel))
    print("ota-files: %s (%d files, %d bytes)" % (tar_path, len(entries),
                                                  os.path.getsize(tar_path)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
