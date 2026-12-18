#!/usr/bin/env python3
"""
Stop the DMA engines that outlive a software restart (S3 and S31).

A restart or panic resets only the CPUs. In v6.1.1 the S31's EMAC and USB OTG
DMAs keep running, and the S3's USB OTG DMA does too, writing into memory the
next boot hands out. On the S31 that was seen as received frames in freed heap.

tools/esp_system-restart-dma.patch is upstream's fix (1a675fde28 on
release/v6.1). It is skipped once present, so an IDF that ships it needs no
change here; delete both files and the hook in CMakeLists.txt then.
"""

import os
import subprocess
import sys
from pathlib import Path

PATCH = Path(__file__).resolve().parent / "esp_system-restart-dma.patch"


def die(msg):
    print(f"patch-restart-dma: {msg}", file=sys.stderr)
    sys.exit(1)


def git_apply(idf, *args):
    return subprocess.run(["git", "apply", *args, str(PATCH)], cwd=idf,
                          capture_output=True, text=True)


def main():
    argv = sys.argv
    if "--idf-path" in argv and argv.index("--idf-path") + 1 < len(argv):
        idf = Path(argv[argv.index("--idf-path") + 1])
    elif os.environ.get("IDF_PATH"):
        idf = Path(os.environ["IDF_PATH"])
    else:
        die("no IDF path: pass --idf-path, or set IDF_PATH")

    if git_apply(idf, "--reverse", "--check").returncode == 0:
        return 0

    check = git_apply(idf, "--check")
    if check.returncode != 0:
        die(f"{PATCH.name} does not apply to {idf}:\n{check.stderr}"
            "  Re-read the restart code there before changing this script.")

    done = git_apply(idf)
    if done.returncode != 0:
        die(f"git apply failed:\n{done.stderr}")
    print("patch-restart-dma: the restart now stops the EMAC, USB and SD DMAs")
    return 0


if __name__ == "__main__":
    sys.exit(main())
