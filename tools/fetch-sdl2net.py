#!/usr/bin/env python3
"""
Fetch SDL_net at a pinned release into the gitignored external/sdl2net.

SDL_net is the satellite library SDL games use for TCP/UDP sockets
(`SDLNet_*`): a thin wrapper over the socket API, no codecs and no other
dependencies. Built as its own shared object beside SDL2, like SDL_mixer.

Pinned by release tag and checked by sha256, as fetch-sdl2.py is.
"""

import hashlib
import os
import shutil
import subprocess
import sys
import tarfile
import urllib.request

VERSION = "2.2.0"
TAG = f"release-{VERSION}"
URL = f"https://github.com/libsdl-org/SDL_net/archive/refs/tags/{TAG}.tar.gz"
SHA256 = "08d741282c0c22b82ed134f09cd319803132289cae06fb47b5ada2752faf0493"

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
out = os.path.join(root, "external", "sdl2net")
patches_dir = os.path.join(root, "user", "sdl2net", "patches")
cache = os.path.join(root, ".cache", f"SDL_net-{VERSION}.tar.gz")
stamp = os.path.join(out, ".stamp")


def digest(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def patches():
    if not os.path.isdir(patches_dir):
        return []
    return sorted(os.path.join(patches_dir, n) for n in os.listdir(patches_dir) if n.endswith(".patch"))


def wanted():
    parts = [f"version {VERSION}", f"sha256 {SHA256}"]
    for p in patches():
        parts.append(f"patch {os.path.basename(p)} {digest(p)}")
    return "\n".join(parts) + "\n"


def main():
    want = wanted()
    if os.path.isfile(stamp) and os.path.isfile(os.path.join(out, "SDL_net.h")):
        with open(stamp) as f:
            if f.read() == want:
                return 0

    os.makedirs(os.path.dirname(cache), exist_ok=True)
    if not os.path.isfile(cache):
        print(f"fetch-sdl2net: downloading {URL}")
        with urllib.request.urlopen(URL) as r, open(cache + ".part", "wb") as f:
            shutil.copyfileobj(r, f)
        os.replace(cache + ".part", cache)
    got = digest(cache)
    if got != SHA256:
        sys.exit(f"fetch-sdl2net: {cache} is {got}, not {SHA256}; remove it and retry")

    tmp = out + ".unpack"
    shutil.rmtree(tmp, ignore_errors=True)
    os.makedirs(tmp)
    with tarfile.open(cache) as t:
        t.extractall(tmp, filter="data")
    src = os.path.join(tmp, f"SDL_net-{TAG}")
    if not os.path.isdir(src):
        sys.exit(f"fetch-sdl2net: {cache} has no {os.path.basename(src)}/")

    shutil.rmtree(out, ignore_errors=True)
    shutil.move(src, out)
    shutil.rmtree(tmp, ignore_errors=True)

    for p in patches():
        r = subprocess.run(["patch", "-p1", "-s", "-i", p], cwd=out)
        if r.returncode != 0:
            sys.exit(f"fetch-sdl2net: {os.path.basename(p)} does not apply")

    with open(stamp, "w") as f:
        f.write(want)
    print(f"fetch-sdl2net: {VERSION} in {os.path.relpath(out, root)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
