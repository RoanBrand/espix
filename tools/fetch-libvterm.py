#!/usr/bin/env python3
"""
Fetch libvterm's release tarball, pinned by sha256, into the gitignored external/libvterm.

Upstream is bzr on launchpad and releases tarballs, so this pins a tarball hash where
fetch-libsmb2.py pins a commit. The tarball already ships the generated encoding tables
(src/encoding/*.inc), so there is no perl step. components/libvterm builds the tree.

Runs on every configure. A stamp naming the version and hash makes that a no-op.
"""

import hashlib
import io
import shutil
import sys
import tarfile
import urllib.request
from pathlib import Path, PurePosixPath

COMPONENT = "libvterm"
VERSION = "0.3.3"
URL = f"https://launchpad.net/libvterm/trunk/v0.3/+download/libvterm-{VERSION}.tar.gz"
SHA256 = "09156f43dd2128bd347cbeebe50d9a571d32c64e0cf18d211197946aff7226e0"

STAMP = ".espix-stamp"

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


def main():
    root = TOOLS.parent
    dest = root / "external" / COMPONENT
    want = f"{VERSION} {SHA256}\n"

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

    (work / STAMP).write_text(want)
    shutil.rmtree(dest, ignore_errors=True)
    work.rename(dest)
    print(f"fetch-libvterm: {COMPONENT} {VERSION} in external/{COMPONENT}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
