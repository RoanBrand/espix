#!/usr/bin/env python3
"""
Fetch SDL_mixer at a pinned release into the gitignored external/sdl2mixer.

SDL_mixer is the satellite library SDL games use for sound effects and music
(`Mix_*`): it is not part of SDL2, and it is built as its own shared object
beside it. The decoders it ships with -- dr_flac, minimp3, stb_vorbis -- are
vendored, so WAV/FLAC/MP3/OGG need nothing else; the codecs it would load from
the system (libmpg123, libvorbis, libFLAC, fluidsynth, timidity, libxmp,
libmodplug, libopus, libwavpack) are not built, and MIDI is silent for now.

Pinned by release tag and checked by sha256, as fetch-sdl2.py is.
"""

import hashlib
import os
import shutil
import sys
import tarfile
import urllib.request

VERSION = "2.8.1"
TAG = f"release-{VERSION}"
URL = f"https://github.com/libsdl-org/SDL_mixer/archive/refs/tags/{TAG}.tar.gz"
SHA256 = "63804b4b2ba503865c0853f102231aeff489b1dfc6dea4750a69e2a8ef54b2bb"

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
out = os.path.join(root, "external", "sdl2mixer")
cache = os.path.join(root, ".cache", f"SDL_mixer-{VERSION}.tar.gz")
stamp = os.path.join(out, ".stamp")


def digest(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def wanted():
    return f"version {VERSION}\nsha256 {SHA256}\n"


def main():
    want = wanted()
    if os.path.isfile(stamp) and os.path.isfile(os.path.join(out, "include", "SDL_mixer.h")):
        with open(stamp) as f:
            if f.read() == want:
                return 0

    os.makedirs(os.path.dirname(cache), exist_ok=True)
    if not os.path.isfile(cache):
        print(f"fetch-sdl2mixer: downloading {URL}")
        with urllib.request.urlopen(URL) as r, open(cache + ".part", "wb") as f:
            shutil.copyfileobj(r, f)
        os.replace(cache + ".part", cache)
    got = digest(cache)
    if got != SHA256:
        sys.exit(f"fetch-sdl2mixer: {cache} is {got}, not {SHA256}; remove it and retry")

    tmp = out + ".unpack"
    shutil.rmtree(tmp, ignore_errors=True)
    os.makedirs(tmp)
    with tarfile.open(cache) as t:
        t.extractall(tmp, filter="data")
    src = os.path.join(tmp, f"SDL_mixer-{TAG}")
    if not os.path.isdir(src):
        sys.exit(f"fetch-sdl2mixer: {cache} has no {os.path.basename(src)}/")

    shutil.rmtree(out, ignore_errors=True)
    shutil.move(src, out)
    shutil.rmtree(tmp, ignore_errors=True)

    with open(stamp, "w") as f:
        f.write(want)
    print(f"fetch-sdl2mixer: {VERSION} in {os.path.relpath(out, root)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
