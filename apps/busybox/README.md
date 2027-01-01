# BusyBox on espix

[BusyBox](https://busybox.net/) 1.38.0: a POSIX shell and the commands a script
reaches for, in one program. It is an optional app (`manual`), built only when
named and never staged into the rootfs, and its tests show what espix's
interfaces still miss. It is GPL-2.0: whoever passes a build on owes its licence
and source with it. `sudo pkg install busybox` on a board installs it; to build it yourself:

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
without loading a program, which matters where starting one costs 30 ms or more.
An applet that needs a fresh process is run through `/proc/self/exe` too.

One file does for all of it: BusyBox takes the applet from the name it is started by.
Install it as Alpine does, the program once and a link for each name (on the S3, `hush`
in place of `ash`):

    sudo mv busybox.staged /bin/busybox
    sudo ln -s busybox /bin/ash
    sudo ln -s ash /bin/sh

The shell finds the other applets itself. Links to those would take the place of the
kernel's own commands of the same names. Nothing of BusyBox is patched.

## How far it gets

BusyBox's own shell tests (`shell/ash_test`, `shell/hush_test`, but not their
`z_slow` groups), run one at a time on the boards with the desktop stopped:

- **S31, ash**: 359 of 366 pass, with at least 79 KB of internal RAM free throughout.
- **S3, hush**: 385 of 396 pass, with at least 39 KB free.

Run them as `/bin/ash` and `/bin/hush`, whose names are in the messages they expect,
and with BusyBox's `.config` exported, as its own `run-all` does.

Most failures share a few causes:

- Tests of leaks need a `memleak` program, which this configuration leaves out.
- The configuration has no Unicode.
- Tests that pipe 100 KB and more through a heredoc run past the time limit.
- On the S3, a signal does not interrupt a loop that never calls the kernel, so
  `hush-signals/continue_and_trap1` has to be killed.
- `ash-signals/signal1` allows a new shell 0.1 s, and fails when it takes longer.

On the S3, BusyBox's `timeout` runs its program but does not end it: without an
MMU it starts itself again, with arguments its own parser then misreads.
