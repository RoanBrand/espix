#!/usr/bin/env python3
"""
Fetch SDL2 at a pinned release into the gitignored external/sdl2.

The tree is upstream's, except for the patches in user/sdl2/patches/, which are
applied here. Their contents are part of the stamp, so adding or editing one
refetches and reapplies rather than looking finished. The patches are four lines
that name espix as a platform -- SDL_config.h's config chain, the platform
string, dynapi's dlopen list and the pthread backend's thread-priority list --
and the intent is to send them upstream, after which they can be dropped.

What is not patched in: the port itself. SDL_config_espix.h and the espix video
and audio backends live in user/sdl2/ and are compiled against this tree, so a
new release is a version bump here rather than a rebase of a forked source.

Pinned by release tag and checked by sha256, as fetch-libsmb2.py pins a commit:
a tarball can be replaced, and a checksum is what notices.
"""

import hashlib
import os
import shutil
import subprocess
import sys
import tarfile
import urllib.request

VERSION = "2.32.10"
TAG = f"release-{VERSION}"
URL = f"https://github.com/libsdl-org/SDL/archive/refs/tags/{TAG}.tar.gz"
SHA256 = "03f9d7c191a837525c9cda6406af2f2e48be02b5e7eb03d949cc9f1e9ca41c8b"

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
out = os.path.join(root, "external", "sdl2")
patches_dir = os.path.join(root, "user", "sdl2", "patches")
cache = os.path.join(root, ".cache", f"SDL-{VERSION}.tar.gz")
stamp = os.path.join(out, ".stamp")


def patches():
    if not os.path.isdir(patches_dir):
        return []
    return sorted(os.path.join(patches_dir, n) for n in os.listdir(patches_dir) if n.endswith(".patch"))


def digest(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def wanted():
    parts = [f"version {VERSION}", f"sha256 {SHA256}"]
    for p in patches():
        parts.append(f"patch {os.path.basename(p)} {digest(p)}")
    return "\n".join(parts) + "\n"


def main():
    want = wanted()
    if os.path.isfile(stamp) and os.path.isfile(os.path.join(out, "include", "SDL.h")):
        with open(stamp) as f:
            if f.read() == want:
                return 0

    os.makedirs(os.path.dirname(cache), exist_ok=True)
    if not os.path.isfile(cache):
        print(f"fetch-sdl2: downloading {URL}")
        with urllib.request.urlopen(URL) as r, open(cache + ".part", "wb") as f:
            shutil.copyfileobj(r, f)
        os.replace(cache + ".part", cache)
    got = digest(cache)
    if got != SHA256:
        sys.exit(f"fetch-sdl2: {cache} is {got}, not {SHA256}; remove it and retry")

    tmp = out + ".unpack"
    shutil.rmtree(tmp, ignore_errors=True)
    os.makedirs(tmp)
    with tarfile.open(cache) as t:
        t.extractall(tmp, filter="data")
    src = os.path.join(tmp, f"SDL-{TAG}")
    if not os.path.isdir(src):
        sys.exit(f"fetch-sdl2: {cache} has no {os.path.basename(src)}/")

    shutil.rmtree(out, ignore_errors=True)
    shutil.move(src, out)
    shutil.rmtree(tmp, ignore_errors=True)

    for p in patches():
        r = subprocess.run(["patch", "-p1", "-s", "-i", p], cwd=out)
        if r.returncode != 0:
            sys.exit(f"fetch-sdl2: {os.path.basename(p)} does not apply")

    with open(stamp, "w") as f:
        f.write(want)
    print(f"fetch-sdl2: {VERSION} in {os.path.relpath(out, root)}"
          f" ({len(patches())} patch{'es' if len(patches()) != 1 else ''})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
