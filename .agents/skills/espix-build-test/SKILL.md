---
name: espix-build-test
description: Build espix, put a kernel on a board over the network, and run its test suites; how to read the results and which mistakes give false ones. Use before building, flashing or testing anything.
---

# Build, flash and test

## Build

```bash
ESPIX_TARGET=esp32s31 tools/idf.sh -DESPIX_BUILD_APPS=OFF build > build.log 2>&1; echo "rc=$?"
grep -nE 'error:|FAILED|undefined reference' build.log
ls -l build-esp32s31/espix.bin
```

- **Send the output to a file and print `$?`.** `build | tail` reports the success of `tail`, not of the build.
- `rc=0` and a new `espix.bin` is a good build. Nothing else is.
- `-DESPIX_BUILD_APPS=OFF` builds the kernel alone and is much faster. The option is remembered, so when you are finished:
  `ESPIX_TARGET=<chip> tools/idf.sh -DESPIX_BUILD_APPS=ON reconfigure`, for each chip you built.
- Build one chip after the other, not at the same time.
- The S3 has a second kernel, for boards without PSRAM. Build it too if you added a buffer, a table or a stack:
  `ESPIX_TARGET=esp32s3 ESPIX_BOARD=esp32s3-nopsram tools/idf.sh build`
- A changed `sdkconfig.defaults*` or `tools/*.patch` is picked up by the next build. Never edit `sdkconfig.<chip>`.
- After a change to the C library (`user/libespix`, `user/include`, `tools/picolibc-*.patch`):
  `tools/build-libc.sh esp32s31`, then `tools/build-libc.sh esp32s3`, one after the other, then the kernel.

| The build says | Do |
|---|---|
| `MALLOC_CAP_SPIRAM` is refused | use `espix_mem.h` (skill `espix-kernel`) |
| the table of syscalls is out of date | `python3 tools/syscalls.py --write` |
| `check-abi` names a symbol | a program needs a name that nothing publishes (skill `espix-apps`) |
| `was generated with <other path>` | the build folder is from another ESP-IDF: `make clean TARGET=<chip>` |
| a patch does not apply | stop and report. Never delete the patch |

## Tests without a board

`make unit` runs the tests in `components/*/test_apps/host` on the computer, in seconds. Code that only calculates
(parsing, packing, drawing) belongs in a file that can be tested there.

## Put a kernel on a board

Only if your job or `AGENTS.local.md` names the board.

```bash
ESPIX_HOST=<address> tools/esp.sh 'uptime' </dev/null                      # does it answer, and since when?
ESPIX_TARGET=esp32s31 ESPIX_HOST=<address> tools/flash-ota.sh > flash.log 2>&1; echo "rc=$?"
ESPIX_HOST=<address> tools/esp.sh 'uname -v' </dev/null                    # '#' and nine digits
shasum -a 256 build-esp32s31/espix.elf | cut -c1-9                         # must be the same nine
```

- **Compare those two numbers every time.** After a failed build `flash-ota.sh` puts the old kernel back without an error,
  and your test then tests the old code.
- Join build, flash and test with `&&`, so that a failure stops the rest.
- For about 40 s after a flash the board still writes to its flash. Before measuring time, wait for
  `archived as` in `dmesg`.

## Ask the board something

```bash
ESPIX_HOST=<address> tools/esp.sh 'free' </dev/null
```

- Always this script, never `ssh` by hand: it has the login. Always `</dev/null`, or it eats the input of a loop.
- It gives up after 30 s: `ESPIX_SSH_TIMEOUT=60` in front allows more.
- espix's own shell has pipes, `&&`, `;`, `>` and variables, but **no loops, no `if`, no wildcards**, and at most 31 words.
- Some options you expect are missing: `<command> --help` lists what there is. Filter on the computer instead.
- On a Mac there is no `timeout`. In zsh, `for x in $LIST` does not split words: put scripts in a file for `bash`.

## Run a suite

```bash
tools/espix target s31                                     # which chip tests/run.sh means; also decides the build
ESPIX_TARGET=esp32s31 bash tools/build-test-app.sh         # the test program, for this chip
ESPIX_HOST=<address> tests/run.sh --suite 10-fs            # one suite, by its name or a part of it
```

- **Run only the suites for what you changed**, one at a time. A full run takes long and is asked for by name.
- Suites that take the screen (`61-desktop`, `63-desktop-term`, `64-gfx`, `67-vnc-console`) need `--apps` as well.
- Before a run: `sudo systemctl stop desktop vnc`. Afterwards start them again, `vnc` first.
- The test program must be for the chip of the board: `file fsroot/home/esp/testapp` says Xtensa (S3) or RISC-V (S31).

| You changed | Suites |
|---|---|
| files, `/dev`, `/proc` | `10-fs`, `12-vfs`, `78-proc` |
| processes, signals, waiting | `30-proc`, `35-signals`, `37-faults`; on the S31 also `32-umode` |
| the shell, its commands | `15-streams`, `70-env`, and the command's own |
| SSH, `scp` | `40-transfer`, `55-sessions`, `56-ssh-keys` |
| the network | `60-net` |
| services | `80-svc` |
| the screen, VNC | `64-gfx`, `67-vnc-console`, `61-desktop` |

**Reading the result**

- The last lines say how many checks passed, failed and were skipped. A skipped check was not tested.
- `fails alone too`: a bug. `passes alone`: it fails only under load, which is a finding as well. Report it with its seed.
- Walls of `<<<dead-session>>>` or `RUN ABORTED: a core dump appeared`: the board crashed, or has an old core dump. Go to
  the skill `espix-debug`.
- `STALE FIRMWARE`: the board does not run what you built.
- Many checks with status 126: programs for the other chip were staged. Build the test program again.

## Add a check

A suite is a shell file in `tests/suites/`, and everything in `tests/lib/` is there already:

```sh
assert_eq       "head prints one line"     "one"      "$(dev_run 'head -n 1 /tmp/x')"
assert_contains "an unknown option is named" "unknown"  "$(dev_run 'head -z /tmp/x')"
assert_status   "and the status is 2"      2          dev_status 'head -z /tmp/x'
```

- `dev_run` sends one command without `;` to an open shell. `dev_status` logs in again to get the exit status, so use it
  sparingly. Files you make on the board have `$ESPIX_WORKER` in their name, and you remove them.
- Bash 3.2, as macOS has it: no `declare -A`, no `mapfile`, no `${x^^}`.
- See the check fail once, on the old kernel or with a wrong expectation. One that cannot fail tests nothing.
- **A suite never runs a program from `apps/`, and never tests updates or flashing.**

[tests/README.md](../../../tests/README.md) has the rest.
