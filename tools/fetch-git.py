#!/usr/bin/env python3
"""
fetch-git.py NAME REPO COMMIT: put a pinned upstream tree into the gitignored external/NAME.

components/NAME builds it, and its patches/*.patch are applied here, in order. Runs on every
configure: a stamp naming the commit and the patches makes that a no-op, and changing either
fetches afresh. A commit rather than a release from a registry, because it is the same tree on
every machine, and can be one nobody has released.
"""

import hashlib
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

STAMP = ".espix-stamp"
NAME, REPO, COMMIT = sys.argv[1:4]
ROOT = Path(__file__).resolve().parent.parent
PATCHES = sorted((ROOT / "components" / NAME / "patches").glob("*.patch"))


def git(*args, cwd):
    done = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)
    if done.returncode != 0:
        sys.exit(f"fetch-git: {NAME}: git {' '.join(args)}:\n{done.stdout}{done.stderr}")
    return done.stdout.strip()


def main():
    digest = hashlib.sha256()
    for p in PATCHES:
        digest.update(p.name.encode())
        digest.update(p.read_bytes())
    want = f"{COMMIT} {digest.hexdigest()[:16]}\n"
    dest = ROOT / "external" / NAME
    stamp = dest / STAMP
    if stamp.is_file() and stamp.read_text() == want:
        return

    # Built beside the destination and swapped in: an interrupted fetch never looks finished, and
    # two targets configuring at once do not meet.
    dest.parent.mkdir(exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f".{NAME}.", dir=dest.parent))
    git("init", "-q", cwd=work)
    git("fetch", "-q", "--depth", "1", REPO, COMMIT, cwd=work)
    git("-c", "advice.detachedHead=false", "checkout", "-q", "FETCH_HEAD", cwd=work)
    if git("rev-parse", "HEAD", cwd=work) != COMMIT:
        sys.exit(f"fetch-git: {REPO} did not give {COMMIT}")
    for p in PATCHES:
        git("apply", "--whitespace=nowarn", str(p), cwd=work)

    (work / STAMP).write_text(want)
    if stamp.is_file() and stamp.read_text() == want:       # the other one was first
        shutil.rmtree(work)
        return
    shutil.rmtree(dest, ignore_errors=True)
    work.rename(dest)
    print(f"fetch-git: {NAME} {COMMIT[:8]}, {len(PATCHES)} patches, in external/{NAME}")


main()
