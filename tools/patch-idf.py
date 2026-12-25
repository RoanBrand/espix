#!/usr/bin/env python3
"""
Apply the patches to ESP-IDF that are plain diffs, in tools/. One that is there
already is skipped, so an IDF that ships a fix needs no change here: delete its
diff and its line below then.

  esp_system-restart-dma.patch  upstream 1a675fde28, on release/v6.1 after v6.1.1.
      A restart resets only the CPUs, and the EMAC, USB and SD DMAs kept writing
      into memory the next boot hands out.
  s31-flash-120m.patch  upstream 65af14e825, on release/v6.1 after v6.1.1.
      The S31's flash at 120 MHz.
  s31-flash-restart.patch  ours; docs/UPSTREAM.md.
      The flash chip is reset before a restart, as the S31's ROM needs it.
  s31-flash-mode.patch  ours.
      The kernel puts the S31's flash on four lines itself, whatever bootloader ran.
"""

import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
PATCHES = ("esp_system-restart-dma.patch", "s31-flash-120m.patch", "s31-flash-restart.patch",
           "s31-flash-mode.patch")


def die(msg):
    print(f"patch-idf: {msg}", file=sys.stderr)
    sys.exit(1)


def git_apply(idf, patch, *args):
    return subprocess.run(["git", "apply", *args, str(HERE / patch)], cwd=idf,
                          capture_output=True, text=True)


def main():
    argv = sys.argv
    if "--idf-path" in argv and argv.index("--idf-path") + 1 < len(argv):
        idf = Path(argv[argv.index("--idf-path") + 1])
    elif os.environ.get("IDF_PATH"):
        idf = Path(os.environ["IDF_PATH"])
    else:
        die("no IDF path: pass --idf-path, or set IDF_PATH")

    for patch in PATCHES:
        if git_apply(idf, patch, "--reverse", "--check").returncode == 0:
            continue
        done = git_apply(idf, patch)
        if done.returncode != 0:
            die(f"{patch} does not apply to {idf}:\n{done.stderr}"
                "  Re-read the code there before changing the patch.")
        print(f"patch-idf: applied {patch}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
