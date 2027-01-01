---
name: espix-apps
description: Write, port or fix a program for espix (apps/, espix-cc, libespix) - building for the S3 and the S31, what Linux programs need changed, where a port goes in the tree, and how to find why it fails. Use for anything that runs as a program rather than in the kernel.
---

# Programs

A program is ordinary C with standard headers. Nothing in it is special to espix.

```bash
tools/espix-cc -Os -Wall -o t t.c                      # the S31
tools/espix-cc --target=esp32s3 -Os -Wall -o t t.c     # the S3
tools/espix-cc --strip t t.staged                      # the copy for the board; for the S3 add --target=esp32s3
```

With a board: `scp t.staged esp@<address>:t`, then run `./t` there. Build for both chips, always.

## The two chips

| | S31 | S3 |
|---|---|---|
| memory | its own; a bad pointer ends the program | the kernel's; **a bad pointer can crash the board** |
| `fork()` | yes | no: `vfork()` with `exec`, or `posix_spawn()` |
| stack | grows as it is used | 16 KB, fixed: **large arrays are `static` or from `malloc`, never local**. `-Wl,-z,stack-size=32768` asks for more |
| a loop that only calculates | can be stopped | sees no signal until it calls something |
| `double` | in software, much slower than `float` | the same |
| a new `libc.so` | programs go on working | every program has to be built again |

## Before you port one

1. **Licence**: any free one will do in `apps/`. Write it in the app's README.
2. **Size**: code and data under about 1 MB. It has to fit into the memory that is free, twice while it loads.
3. **What it needs**: look through its source for `fork(`, `mmap(`, `dlopen(`, `epoll`, `inotify`, `locale`, threads and
   `/proc/...`, then look each up in [docs/POSIX.md](../../../docs/POSIX.md).

`apps/README.md` lists the apps there are. A similar one is the best start: `apps/sqlite` for a program of a few files,
`apps/htop` for one with a `configure` script, `apps/mosquitto` for a server.

## Port it

1. Build it for Linux first, in Docker, with the options you intend to use. It has to work there.
2. Put it in `apps/<name>/`:

   | File | |
   |---|---|
   | `fetch-<name>.sh` | downloads one fixed version into `third_party/` and checks its SHA-256. Upstream's source is never committed |
   | `CMakeLists.txt`, or an executable `build.sh <target> <output>` | builds it |
   | `targets` | the chips it runs on, one a line |
   | `manual` | an empty file: built only when named, and not in a release. Every new app starts so |
   | `README.md` | what it is, how to build and use it, what is missing, its licence |
   | `.gitignore` | `third_party/`, `build*/` |

3. `tools/build-apps.sh <name>` builds it into `apps/<name>/build-<chip>/<name>.staged`.
4. **Change settings, not source.** Most differences are options in its config header, or `-D` flags. If its source must
   change, keep a small patch and say why in the README.
5. Add a line to the table in `apps/README.md`.
6. For `sudo pkg install <name>` it also needs a recipe in another repository, espix-packages, whose README says how. Only if the
   job asks for it.

**If espix lacks something**, do not write a substitute into the app. Report what is missing, with the smallest program
that shows it: a fix in the kernel or the C library helps every program.

## When it does not build

| Message | Cause |
|---|---|
| `undefined reference to 'x'` | the C library lacks `x`. `git grep -nw x -- user` to be sure, then report it |
| a header is missing | look in `user/include/`. If it is Linux's own (`linux/...`), the program can often do without that part |
| `__linux__` is not defined | right: it is espix, and `__ESPIX__` is. Give the program's platform switch a branch, or `-D` what it wants to know |
| the compiler's own configure test fails to run | it is a cross build: `./configure --host=...`, and answers given by hand, as in `apps/htop/build.sh` |

## When it does not run

| On the board | Cause |
|---|---|
| `built for Xtensa; this kernel runs RISC-V` | the other chip's file |
| `Exec format error` | the file is cut off. `df`: is the disk full? |
| `permission denied` | `chmod +x` |
| `undefined symbol: x`, `Can't find symbol x` | the kernel does not publish `x`. See `dmesg` |
| `built for an older espix` | build it again |
| it starts and does nothing, or hangs | `strace ./t`: the last line is the call it waits in |
| `Function not implemented` in `strace` | that call is missing in espix. Report it |
| it crashes on the S3 only | most often the stack. Then a pointer: run it on the S31, which names the address |

`dmesg` has the kernel's side of every failed start and crash. Skill `espix-debug` has the rest.

## Graphics and sound

LVGL: start from `apps/lvgl-demo`. SDL2: [docs/SDL.md](../../../docs/SDL.md), S31 only. Straight to the screen: `apps/plasma`.
