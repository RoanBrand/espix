# musl on espix

[musl](https://musl.libc.org/) 1.2.5, a second libc for the S31. espix's own is
picolibc with `libespix`, on every chip, and stays the one apps use: musl is here
because it expects nothing but Linux of the kernel. A program on it, and its own
test suite, show what espix's system calls still miss. It is optional (`manual`)
and nothing of it goes into the rootfs.

    tools/build-apps.sh musl                  # musl, and apps/hello on it: build-esp32s31/musl.staged
    apps/musl/musl-cc -Os -o prog prog.c      # any other program
    tools/espix-cc --strip prog prog.staged

`fetch-musl.sh` fetches the pinned release; `build.sh` builds it with Espressif's
GCC for `rv32imafc`/`ilp32f`, musl's `riscv32-sp`. One patch
(`riscv32-single-float.patch`): `setjmp` and `longjmp` save the FPU's registers
with instructions only a double-precision one has. `musl-cc` is the compiler with
musl's headers, start files and library, as `musl-gcc` is on Linux.

- **Static programs only**, so each carries its libc: hello is 34 KB, against 3 KB
  over the shared `/lib/libc.so`.
- **The S31 only**: musl has no official Xtensa port.
- **A program is built for one libc.** Types differ in size and `errno` in name,
  so an app built with `espix-cc` cannot use musl, nor the other way round.
- espix's graphics and audio are `user/libespix/gfx.c` and `audio.c`, compiled
  into the program.
- musl's `vfork()` is a plain `fork()`, and changing a resource limit fails with
  EPERM.
- 1.2.5's `iconv` has CVE-2025-26519: no untrusted text through it.

## The tests

`libc-test.sh` builds [libc-test](https://wiki.musl-libc.org/libc-test.html)'s
functional and regression tests with either libc:

    apps/musl/libc-test.sh musl
    apps/musl/libc-test.sh picolibc [esp32s3]

Copy `build-<target>/libc-test-<libc>` to the board, to a USB stick or
`/home/esp`, and run its `run.sh` under BusyBox's shell (`apps/busybox`), with the
desktop stopped; a range runs a part, as an SSH command has its time limit:

    sh /media/usb/libc-test-musl/run.sh 1 60

On the S31:

- **musl**: 113 of 138 pass. What fails is mostly the kernel's: SysV IPC, record locks
  (`fcntl`), robust and priority-inheriting mutexes, resource limits, queued
  real-time signals, hard links and `/dev/shm` for `sem_open` and `shm_open`, a
  file's exact times. `strptime`, `strtold`, `wordexp` and two of the `regex` ones
  are musl's own.
- **picolibc**: 119 build and 80 of them pass. It has no UTF-8 in this build, no
  `pthread_cancel`, and rounds the smallest numbers to zero.
