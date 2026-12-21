# BusyBox on espix

[BusyBox](https://busybox.net/) 1.38.0: a POSIX shell and the commands a script
reaches for, in one program. It is a trial: a manual app (`manual`), built only
when named and never staged into the rootfs.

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

BusyBox's own shell tests (`shell/ash_test`, `shell/hush_test`), run on the
boards:

- **S31, ash**: 234-269 of 367 pass, depending on the run. Most failures are
  the descriptor budget (KNOWN-ISSUES: Processes): the suite nests six shells,
  and pipes and execs fail with EMFILE once IDF's 40-entry table is full.
  Others are real gaps: `/dev/fd/N` listings, `/proc/<pid>/status` signal masks,
  root's home at `/`, no Unicode, and a trap's `return` in a loop that once ran
  for ever.
- **S3, hush**: scripts, subshells, pipelines and heredocs run; the test suite
  panics the board (KNOWN-ISSUES: S3).
