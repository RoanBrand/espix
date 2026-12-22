#!/usr/bin/env python3
"""
Fetch esp_lwext4 and its lwext4 core at pinned revisions, and patch both.

**Why not the component manager.** It hashes every file of a git dependency,
including the submodule's `lwext4/.git` file -- and that file holds a relative
path to the downloader's own cache, so the hash in the lock file only ever
matched on the machine that wrote it. Fetching by commit id here gives the same
guarantee (git verifies the content) without that. The result goes to the
gitignored external/esp_lwext4, which CMakeLists.txt adds as a component.

The core is gkostka/lwext4's own HEAD rather than the 2022 commit the port's
submodule records: upstream's 2026 fixes include the journal's checksums, which
it wrote in host byte order, so Linux and e2fsck refused to replay any
transaction lwext4 journaled.

The changes are patch files, so the applied change and what goes upstream are the
same bytes:

- **lwext4-csum-seed.patch** (core). e2fsprogs 1.47 and later set
  INCOMPAT_CSUM_SEED, and every metadata checksum on such a volume is seeded from
  s_checksum_seed rather than the UUID. Without it no current Linux volume mounts.
- **lwext4-xattr-refcount.patch** (core). Linux shares one xattr block between
  inodes with identical attributes; freeing an inode freed the block whatever its
  reference count, under the other inodes still pointing at it.
- **lwext4-journal-features.patch** (core). A journal with a feature lwext4 does
  not know (fast commits, say) is refused rather than replayed or written.
- **lwext4-mount-state.patch** (core). A writable mount set the superblock's
  error flag as its "mounted" mark, so a volume pulled while mounted came back to
  Linux as one with errors; and an unmount wrote "valid" over any error flag
  Linux had set. It now clears the valid flag only on a volume without a journal,
  as Linux does, and an unmount restores the state the mount found.
- **lwext4-io-errors.patch** (core). The journal asserted that every read of
  its own copy of a block succeeded, so a stick pulled during a write aborted
  the board. An unreadable copy now counts as a failed write already did, and an
  aborted transaction skips its rollback. ext4_umount() stopped at a failed
  superblock write and kept the mount slot; it now tears down regardless.
- **lwext4-journal-replay.patch** (core). Two ways a crash replayed the wrong
  thing. A freed metadata block was revoked only while an older copy of it was
  unwritten, so a copy already written in place, still in the log, came back
  over whatever the block held next: file data, after a freed extent block was
  reused. It is now revoked whenever the journal tracks it, as JBD2 does. And a
  full journal moved its tail in memory only, then reused the space, so the tail
  on disk pointed into overwritten log; the journal superblock is now written
  before the space is.
- **lwext4-dir-errors.patch** (core). `ext4_dir_entry_next()` returned NULL
  both at the end of a directory and when a block could not be read, so a
  listing that failed part-way looked like a shorter directory.
  `ext4_dir_entry_get()` says which.
- **lwext4-times.patch** (core). lwext4 never stamped a time: new inodes, writes,
  links and unlinks left them at zero. With a source set by
  ext4_time_source_set(), it stamps the times Linux does; without one it is
  unchanged.
- **lwext4-append.patch** (core). O_APPEND moved to the file's end once, at
  open, so two writers appending to one file wrote over each other.
- **esp_lwext4-extent-csum-seed.patch** (port). The port's extent blocks were
  checksummed from the UUID, as the core's were.
- **esp_lwext4-state-eio.patch** (port). A device that could not do I/O, a
  pulled stick, reached apps as EINVAL; it is EIO, as on Linux.

Runs on every configure. A stamp naming both revisions and every patch makes
that a no-op; when any of them changes, the tree is fetched and patched afresh.
The core patches belong upstream; drop each one as it lands.
"""

import hashlib
import shutil
import subprocess
import sys
from pathlib import Path

COMPONENT = "esp_lwext4"
PORT_REPO = "https://github.com/huming2207/esp_lwext4.git"
PORT_REVISION = "d774c178f0211d62d3f0d49e9164aa655573ecfe"
# gkostka/lwext4's HEAD, newer than the 58bcf89 PORT_REVISION's submodule records.
CORE_REPO = "https://github.com/gkostka/lwext4.git"
CORE_REVISION = "b2d8fe025940cf4091fc40334aedd64d56034cdc"

STAMP = ".espix-stamp"

# (patch file, "core" or "port", file it changes, a string only there once applied).
PATCHES = [
    ("lwext4-csum-seed.patch", "core", "include/ext4_super.h", "ext4_sb_csum_seed"),
    ("lwext4-xattr-refcount.patch", "core", "src/ext4_fs.c", "ext4_fs_put_xattr_block"),
    ("lwext4-journal-features.patch", "core", "src/ext4_journal.c",
     "~JBD_KNOWN_INCOMPAT_FEATURES"),
    ("lwext4-mount-state.patch", "core", "src/ext4_fs.c", "fs->mount_state = tmp;"),
    ("lwext4-times.patch", "core", "src/ext4_fs.c", "ext4_time_source_set"),
    ("lwext4-io-errors.patch", "core", "src/ext4_journal.c",
     "an unreadable journal copy counts as a failed write does"),
    ("lwext4-journal-replay.patch", "core", "src/ext4_journal.c",
     "espix: always, as JBD2 does."),
    ("lwext4-dir-errors.patch", "core", "src/ext4.c", "int ext4_dir_entry_get("),
    ("lwext4-append.patch", "core", "src/ext4.c", "espix: each append goes to the end"),
    ("esp_lwext4-extent-csum-seed.patch", "port", "port/lwext4_extent.c",
     "ext4_sb_csum_seed(&inode_ref->fs->sb)"),
    ("esp_lwext4-state-eio.patch", "port", "port/lwext4_port_bdl.c",
     "a device that cannot do I/O now"),
]

TOOLS = Path(__file__).resolve().parent


def die(msg):
    print(f"patch-lwext4: {msg}", file=sys.stderr)
    sys.exit(1)


def git(*args, cwd):
    done = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)
    if done.returncode != 0:
        die(f"git {' '.join(args)} failed in {cwd}:\n{done.stdout}{done.stderr}")
    return done.stdout


def fetch(repo, revision, into):
    into.mkdir(parents=True, exist_ok=True)
    git("init", "-q", cwd=into)
    git("fetch", "-q", "--depth", "1", repo, revision, cwd=into)
    git("-c", "advice.detachedHead=false", "checkout", "-q", "FETCH_HEAD", cwd=into)
    got = git("rev-parse", "HEAD", cwd=into).strip()
    if got != revision:
        die(f"{repo} gave {got}, not {revision}")


def apply(tree, name, label):
    patch = str(TOOLS / name)
    check = subprocess.run(["git", "apply", "--check", patch], cwd=tree,
                           capture_output=True, text=True)
    if check.returncode != 0:
        die(f"{name} does not apply to the {label}:\n{check.stderr}")
    git("apply", patch, cwd=tree)
    print(f"patch-lwext4: applied {name} to the {label}")


def stamp_text():
    parts = [PORT_REVISION, CORE_REVISION]
    for name, _, _, _ in PATCHES:
        parts.append(hashlib.sha256((TOOLS / name).read_bytes()).hexdigest())
    return " ".join(parts) + "\n"


def main():
    root = TOOLS.parent
    dest = root / "external" / COMPONENT
    want = stamp_text()

    try:
        if (dest / STAMP).read_text() == want:
            return 0
    except OSError:
        pass

    # Built beside the destination and swapped in, so an interrupted fetch never
    # leaves a half-patched tree that looks finished.
    work = dest.with_name(COMPONENT + ".tmp")
    shutil.rmtree(work, ignore_errors=True)
    fetch(PORT_REPO, PORT_REVISION, work)
    core = work / "lwext4"
    fetch(CORE_REPO, CORE_REVISION, core)

    trees = {"core": core, "port": work}
    for name, which, where, marker in PATCHES:
        target = trees[which] / where
        if not target.is_file():
            die(f"the {which} has no {where}; it is not the tree this expects.")
        if marker not in target.read_text(encoding="utf-8"):
            apply(trees[which], name, which)

    (work / STAMP).write_text(want)
    shutil.rmtree(dest, ignore_errors=True)
    work.rename(dest)
    print(f"patch-lwext4: {COMPONENT} {PORT_REVISION[:8]} with lwext4 "
          f"{CORE_REVISION[:8]} in external/{COMPONENT}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
