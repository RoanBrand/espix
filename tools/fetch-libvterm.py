#!/usr/bin/env python3
"""
Fetch libvterm's release tarball, pinned by sha256, into the gitignored external/libvterm.

Upstream is bzr on launchpad and releases tarballs, so this pins a tarball hash where
fetch-libsmb2.py pins a commit. The tarball already ships the generated encoding tables
(src/encoding/*.inc), so there is no perl step. components/libvterm builds the tree.

Then applies espix's patches to it (tools/libvterm-*.patch, each a plain diff that could go
upstream): the screen's rows as a ring, so a full scroll moves no cells, a cell size the
build may set, and scrollback popped back at a resize's new width rather than its old one.

Runs on every configure. A stamp naming the version, its hash and each patch's makes that a
no-op; changing a patch fetches afresh.
"""

import hashlib
import io
import shutil
import subprocess
import sys
import tarfile
import urllib.request
from pathlib import Path, PurePosixPath

COMPONENT = "libvterm"
VERSION = "0.3.3"
URL = f"https://launchpad.net/libvterm/trunk/v0.3/+download/libvterm-{VERSION}.tar.gz"
SHA256 = "09156f43dd2128bd347cbeebe50d9a571d32c64e0cf18d211197946aff7226e0"

STAMP = ".espix-stamp"

# (patch, file it changes, a string only there once it is applied)
PATCHES = [
    ("libvterm-screen-ring.patch", "src/screen.c", "buffer_linearize("),
    ("libvterm-cell-chars.patch", "include/vterm.h", "#ifndef VTERM_MAX_CHARS_PER_CELL"),
    ("libvterm-sb-pop-width.patch", "src/screen.c", "pushed while the screen was wider"),
]

TOOLS = Path(__file__).resolve().parent


def die(msg):
    print(f"fetch-libvterm: {msg}", file=sys.stderr)
    sys.exit(1)


def download(url):
    try:
        with urllib.request.urlopen(url, timeout=60) as r:
            return r.read()
    except OSError as e:
        die(f"downloading {url} failed: {e}")


def extract(data, into):
    top = f"libvterm-{VERSION}"
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as tar:
        members = []
        for m in tar.getmembers():
            if m.name == top:
                continue
            path = PurePosixPath(m.name)
            if path.parts[0] != top or ".." in path.parts or not (m.isfile() or m.isdir()):
                die(f"unexpected tarball entry {m.name!r}")
            m.name = str(PurePosixPath(*path.parts[1:]))
            members.append(m)
        if hasattr(tarfile, "data_filter"):
            tar.extractall(into, members=members, filter="data")
        else:
            tar.extractall(into, members=members)


def apply(tree, name, path, marker):
    patch = str(TOOLS / name)
    for args in (["--check"], []):
        done = subprocess.run(["git", "apply", *args, patch], cwd=tree, capture_output=True, text=True)
        if done.returncode != 0:
            die(f"{name} does not apply to {VERSION}:\n{done.stdout}{done.stderr}")
    # git apply inside another repository can skip a path silently: check it landed.
    if marker not in (tree / path).read_text():
        die(f"{name} reported success but {path} is unchanged")


def main():
    root = TOOLS.parent
    dest = root / "external" / COMPONENT
    want = " ".join([VERSION, SHA256] + [hashlib.sha256((TOOLS / n).read_bytes()).hexdigest()
                                         for n, _, _ in PATCHES]) + "\n"

    try:
        if (dest / STAMP).read_text() == want:
            return 0
    except OSError:
        pass

    data = download(URL)
    got = hashlib.sha256(data).hexdigest()
    if got != SHA256:
        die(f"{URL} has sha256 {got}, not {SHA256}")

    # Built beside the destination and swapped in, so an interrupted fetch never looks finished.
    work = dest.with_name(COMPONENT + ".tmp")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    extract(data, work)

    for inc in ("DECdrawing.inc", "uk.inc"):
        if not (work / "src" / "encoding" / inc).is_file():
            die(f"{VERSION} does not ship src/encoding/{inc}; generate it from the .tbl "
                f"with upstream's tbl2inc_c.pl and teach this script to do so.")

    for name, path, marker in PATCHES:
        apply(work, name, path, marker)

    (work / STAMP).write_text(want)
    shutil.rmtree(dest, ignore_errors=True)
    work.rename(dest)
    print(f"fetch-libvterm: {COMPONENT} {VERSION}, patched, in external/{COMPONENT}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
