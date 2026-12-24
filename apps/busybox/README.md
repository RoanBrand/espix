# BusyBox on espix

[BusyBox](https://busybox.net/) 1.38.0: a POSIX shell and the commands a script
reaches for, in one program. It is an optional app (`manual`), built only when
named and never staged into the rootfs, and its tests show what espix's
interfaces still miss. It is GPL-2.0: whoever passes a build on owes its licence
and source with it.

    tools/build-apps.sh busybox        # apps/busybox/build-<target>/busybox.staged

`build.sh` fetches the pinned release (`fetch-busybox.sh`), starts from
`allnoconfig`, applies `config.common` and `config.<target>`, and builds it with
`tools/espix-cc`. `espix-compat.h` is forced into every file: picolibc declares
newlib's three-argument `itoa` and `utoa`, and BusyBox has its own.

The shell differs by chip:

- **S31**: `sh` is ash, the shell Alpine and OpenWrt use. hush is there too. The
  app runs in U-mode and forks.
- **S3**: `sh` is hush, the one BusyBox shell built for a CPU without an MMU. It
  runs a subshell by re-running itself through `/proc/self/exe`.

`FEATURE_SH_STANDALONE` runs an applet inside the shell, or in a fork of it,
without loading a program, which matters on a board where starting one costs
about 300 ms. An applet that needs a fresh process is run through
`/proc/self/exe` too.

Installed as `/bin/sh`, one file does: BusyBox takes the applet from its name,
and the shell finds the rest itself. Everything it needs from espix is
libespix's and the kernel's; nothing of BusyBox is patched.

## How far it gets

BusyBox's own shell tests (`shell/ash_test`, `shell/hush_test`, but not their
`z_slow` groups), run one at a time on the boards with the desktop stopped:

- **S31, ash**: 346 of 366 pass, with at least 31 KB of internal RAM free
  throughout.
- **S3, hush**: 370 of 395 pass, with at least 38 KB free.

Most failures share a few causes:

- No `/proc/<pid>/fd` or `SigIgn` in `/proc/<pid>/status`, and no `mkfifo`
  (KNOWN-ISSUES: Filesystem).
- Tests that need a `printf` or `memleak` program, which this configuration
  leaves out.
- The configuration has no Unicode.
- Tests that pipe 100 KB and more through a heredoc run past the time limit.
- On the S3, a signal does not interrupt a loop that never calls the kernel.

On the S3, BusyBox's `timeout` runs its program but does not end it: without an
MMU it starts itself again, with arguments its own parser then misreads.
