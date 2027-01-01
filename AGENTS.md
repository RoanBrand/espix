# Working on espix: a guide for AI agents

espix is a small Unix-like operating system for ESP32 chips, in C, on Espressif's ESP-IDF v6.1.1 and FreeRTOS.
Programs are ordinary C and use Linux's system calls.

| Chip | Name in the build | Processor | Programs |
|---|---|---|---|
| ESP32-S3 | `esp32s3`, `s3` | Xtensa, no MMU | share the kernel's memory; `vfork`, no `fork` |
| ESP32-S31 | `esp32s31`, `s31` | RISC-V, with an MMU | have memory of their own; `fork` |

**If there is a file `AGENTS.local.md` beside this one, read it now.** It says which boards are on this desk and what on them
must not be touched. Without it, or without a job that names a board, do not use a board at all: build, and test on
the computer.

## Never

Only the person you work for can lift one of these, in plain words, and for that one time.

1. **Never erase or overwrite a board's files.** No `make flash-fs`, `make flash-all`, `esptool erase-flash`, or
   `esptool write-flash` by hand. `make flash-ota` is the way to put a kernel on a board.
2. **Never push, tag, release, or write on GitHub.** No `git push`, `gh pr`, `gh issue`, `make release*`.
3. **Never commit unless the job says so.** If it does: one topic a commit, and name each file (`git add a.c b.c`), never
   a directory, `-A` or `-a`. Untracked files you did not make belong to somebody.
4. **Never print or copy secrets**: `fsroot/etc/wifi.conf`, `.espix/askpass.sh`, `.espix/smb.conf`; on a board
   `/etc/shadow`, `/etc/smbpasswd`, `/etc/wifi.conf`, `/etc/vpn*`, `/var/lib/tailscale`.
5. **Never `git stash`, `git reset --hard`, `git checkout .` or `git clean`.** The tree may hold somebody's work.
6. **Never add GPL code to the kernel.** `components/`, `main/`, `loader/` and `user/` are MIT, BSD, Apache or 0BSD only.
   A program in `apps/` may have any free licence.
7. **Never run two builds of one target, or suites on two boards, at once.** They share `fsroot/`.
8. **Never change a test, a limit or an expected number to make a failure go away.** Report the failure.

## Stop and ask

Stop, and say what you found, when:

- the job needs a change you were not asked for, above all in locks, signals, the program loader, drivers, updates
  (`espix_ota`, `loader/`) or the partition table;
- you have tried two fixes for the same failure and it is still there;
- a board stops answering, restarts by itself, or shows a core dump;
- the code says something other than the job or the docs;
- you would have to guess a hardware fact. Registers, pins and sizes come from a datasheet, IDF's source or a
  measurement, never from memory.

A clear report of what you could not do is a good result. A guess written as a fact is the worst one.

## How to work

1. Read the job. Say in one sentence what will be different when it is done.
2. Load the skill for it, from `.agents/skills/`:

   | The job is about | Skill |
   |---|---|
   | building, flashing, running tests | `espix-build-test` |
   | anything in `components/`, `main/`, `loader/`, `user/` | `espix-kernel` |
   | a program: writing one, porting one, `apps/` | `espix-apps` |
   | a crash, a hang, a wrong or odd result | `espix-debug` |
   | pins, flash, PSRAM, caches, USB, DMA, a new chip | `espix-hardware` |

3. Find how the code does it today: `git grep -n <name>`. Copy the nearest example in the same file. espix nearly always
   has a helper already.
4. Make the smallest change that does the job.
5. Build it for **both** chips, since the same source serves both.
6. Test it. Show that the test fails without your change, or say that you did not check.
7. Update the docs the change makes wrong.
8. Report, in the form at the end of this page.

## Commands

```bash
ESPIX_TARGET=esp32s31 tools/idf.sh -DESPIX_BUILD_APPS=OFF build    # the kernel for one chip, 1 to 3 minutes
ESPIX_TARGET=esp32s3  tools/idf.sh -DESPIX_BUILD_APPS=OFF build
tools/idf.sh -DESPIX_BUILD_APPS=ON reconfigure                     # afterwards: the option stays off otherwise
make unit                                                         # tests on the computer, no board
tools/espix-cc -Os -o t t.c                                       # a program for the S31
tools/espix-cc --target=esp32s3 -Os -o t t.c                      # a program for the S3
```

Never call `idf.py`: it is not on the path, and it would write a `build/` that nothing reads. With a board, see the skill
`espix-build-test`.

## The source

| Directory | What is in it |
|---|---|
| `main/` | `espix_main.c`: what starts at boot, in order |
| `components/espix_kernel` | the kernel log, memory (`espix_mem.h`), kernel threads, shutdown |
| `components/espix_fs` | the filesystem every path goes through: `vfs.c`, `node.c`, `/dev`, `/proc`, `/run`, permissions |
| `components/espix_mount`, `espix_usb` | disks: USB, FAT, exFAT, ext4, `/etc/fstab` |
| `components/espix_proc` | processes: starting programs (`exec.c`), signals, pipes, system calls (`umode_sys.c`), the S31's MMU (`umode*.c`) |
| `components/espix_shell`, `espix_tty` | the shell, sessions and terminals |
| `components/espix_cmds` | the built-in commands, one `cmd_*.c` for each group |
| `components/espix_net` | WiFi, Ethernet, routing, downloads (`fetch.c`), the VPN server |
| `components/espix_ssh`, `espix_smbd`, `espix_nfsd` | the servers |
| `components/espix_svc` | services and timers, in systemd's file format |
| `components/espix_pkg` | packages ([PACKAGES](docs/PACKAGES.md)) |
| `components/espix_ota`, `loader/` | updates, and the small program that installs a kernel |
| `components/espix_display` | the screen, drawing, and the VNC server (`rfb.c`) |
| `components/espix_desktop`, `espix_lvgl` | the desktop and its apps, on LVGL |
| `components/espix_audio`, `espix_bt`, `espix_i2s` | sound |
| `user/libespix`, `user/include` | the C library's half that calls the kernel, linked into programs |
| `apps/` | programs, each a project of its own |
| `tests/` | `suites/` run against a board; `app/` is the program they use |
| `tools/` | build scripts, and the patches to other people's code |
| `boards/`, `profiles/`, `partitions/` | settings for modules, for debugging builds, and flash layouts |

Not source: `build*/`, `external/`, `managed_components/`, `fsroot/`, `sdkconfig.*` (but `sdkconfig.defaults*` is).
Never edit them. Code there that needs a change gets a patch in `tools/`, as `tools/lwip-*.patch` with
`tools/patch-lwip.py`.

Docs worth knowing: [ARCHITECTURE](docs/ARCHITECTURE.md), whose "Platform rules" each cost a bug;
[POSIX](docs/POSIX.md), what works and how it differs from Linux; [KNOWN-ISSUES](docs/KNOWN-ISSUES.md): look there before
you report a bug; [ROADMAP](docs/ROADMAP.md).

## Style

**Code**

- C, as the file around it is written: 4 spaces, `const` where it can be, `static` for what one file uses,
  early returns, `espix_` in front of public names.
- Comments are one line, and only for what a reader could not see from the code. Say what is true now. No history, no
  issue numbers, nothing that repeats the code.
- No new abstraction for one user. No option nobody asked for. Delete what your change leaves unused.
- Linux is the model: a command, option, error number or message is what Linux has. Try it on a real one
  (`docker run --rm debian:stable-slim ...`) instead of remembering.
- No command, log line or kernel code that exists only for a test. Test code goes in `tests/app`.

**Docs**

- Short, in plain words, and only what is true now. Not what was, and not how it was found.
- Numbers are measured, with what they were measured on. Never estimate one and write it as a fact.

**Commits**: `area: what is true now`, for example `fs: fchdir()` or `vnc: a resize is black until it is drawn`. Then
at most a few lines on why.

## What suits which model

| A good job for a small model | Not without somebody who knows espix well |
|---|---|
| an option a command lacks, compared with Linux | locks, wake-ups, anything that waits |
| porting a small program | signals, `exec`, the loader, the MMU code |
| tests that run on the computer | interrupt handlers, DMA, caches, drivers |
| a missing libc or system call with a clear Linux page | updates, the partition table, the boot order |
| docs: checking each statement against the code | memory corruption, and failures seen once in many runs |

## Done means

- [ ] both chips build, with no new warnings in files you touched;
- [ ] `make unit` passes, if you touched what it covers;
- [ ] the change was tried, and you saw the result yourself: on a board if the job has one;
- [ ] errors were tried too: a missing file, no memory, no permission, an empty input;
- [ ] `git diff` holds only this job. You read every line of it;
- [ ] the docs are right again.

## The report

```
Done: <one sentence: what is different now>
Files: <each file, and why>
Checked: <command> -> <what it printed, copied, not retold>
Not checked: <what you did not or could not test>
Unsure: <what the reviewer should look at first>
```

Write "not checked" rather than "should work". The reviewer begins with what you did not check.
