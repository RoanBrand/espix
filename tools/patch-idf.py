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
  esp_eth-psram.patch  upstream 2e61056dbc and others, on release/v6.1 after v6.1.1.
      The Ethernet DMA's buffers may be in PSRAM.
  eth-psram-tx.patch  ours; docs/UPSTREAM.md.
      But not those to transmit from: PSRAM can be too late at a gigabit. And a received
      packet waits for its reader in PSRAM, as WiFi's do.
  lwip-mbox-psram.patch  ours.
      The storage of a socket's queue is in PSRAM; only its lock has to be internal.
  lwip-protect-spinlock.patch  ours; docs/UPSTREAM.md.
      lwIP's shortest sections, some ten a packet, are guarded by a spinlock and no mutex.
  freertos-idle-core.patch  ours; docs/UPSTREAM.md.
      A task that wakes gets an idle core before a busy one is interrupted for it.
"""

import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
PATCHES = ("esp_system-restart-dma.patch", "s31-flash-120m.patch", "s31-flash-restart.patch",
           "s31-flash-mode.patch", "esp_eth-psram.patch", "eth-psram-tx.patch",
           "lwip-mbox-psram.patch", "lwip-protect-spinlock.patch", "freertos-idle-core.patch")
# A patch that changes what another added: with it there, so is the other.
ON_TOP = {"esp_eth-psram.patch": "eth-psram-tx.patch"}


def die(msg):
    print(f"patch-idf: {msg}", file=sys.stderr)
    sys.exit(1)


def git_apply(idf, patch, *args):
    return subprocess.run(["git", "apply", *args, str(HERE / patch)], cwd=idf,
                          capture_output=True, text=True)


def there(idf, patch):
    return patch is not None and git_apply(idf, patch, "--reverse", "--check").returncode == 0


def main():
    argv = sys.argv
    if "--idf-path" in argv and argv.index("--idf-path") + 1 < len(argv):
        idf = Path(argv[argv.index("--idf-path") + 1])
    elif os.environ.get("IDF_PATH"):
        idf = Path(os.environ["IDF_PATH"])
    else:
        die("no IDF path: pass --idf-path, or set IDF_PATH")

    for patch in PATCHES:
        if there(idf, patch) or there(idf, ON_TOP.get(patch)):
            continue
        done = git_apply(idf, patch)
        if done.returncode != 0:
            die(f"{patch} does not apply to {idf}:\n{done.stderr}"
                "  Re-read the code there before changing the patch.")
        print(f"patch-idf: applied {patch}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
