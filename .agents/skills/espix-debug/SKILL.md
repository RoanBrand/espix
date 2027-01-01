---
name: espix-debug
description: Find the cause of a crash, a hang, a restart, a failing test or a strange result on an espix board - what to read first, in which order, and how not to be fooled by your own test. Use before you propose any cause.
---

# Finding a cause

## First, always

Before you think about causes, ask the board how it is:

```bash
ESPIX_HOST=<address> tools/esp.sh 'uptime' </dev/null      # did it restart? "last reset" says how
ESPIX_HOST=<address> tools/esp.sh 'coredump' </dev/null    # what crashed, if something did
ESPIX_HOST=<address> tools/esp.sh 'dmesg' </dev/null       # the kernel's log
ESPIX_HOST=<address> tools/esp.sh 'free' </dev/null        # memory: "internal" is the one that runs out
ESPIX_HOST=<address> tools/esp.sh 'df' </dev/null          # a full disk makes errors that look like something else
ESPIX_HOST=<address> tools/esp.sh 'uname -v' </dev/null    # is it the kernel you built? (skill espix-build-test)
```

- A board that crashes and restarts looks like a bad network: connections end, output stops, results differ each time.
- **Never run `crash`.** It crashes the board on purpose, and writes over the record of the real crash.
- Save a core dump before you flash anything: `make coredump PORT=<serial port> > dump.txt`. It needs the exact
  `build-*/espix.elf` that was running.

## Is it your test?

In this project the test was wrong more often than the system. Before you believe a result:

1. **Show that the test can succeed.** Run it once on something known to be good, and see real output.
2. **Show that it can fail.** Run it on the old kernel, or with a wrong expectation.
3. **Look at the whole output.** Nothing may be concluded from a line that is absent after `grep`, `head` or `tail`: read it
   without the filter first.
4. **Take the exit status where it arises.** After `a | b`, `$?` is `b`'s.
5. An empty answer is not a zero, not a "no", and not a pass.

Compare with `main` before blaming your change: build and flash it, and run the same test as often.

## Crashes

| You see | Meaning | Next |
|---|---|---|
| `fault in task 'x' at 0x...` | the address of the instruction | `$(tools/espix-cc --target=<chip> --tool=addr2line) -pfiaC -e build-<chip>/espix.elf 0x...` |
| a crash in `malloc`, `free`, or FreeRTOS's lists | memory was damaged **earlier, by something else** | do not look at the function that crashed. `make PROFILE=heapdebug` finds the damaged block |
| it moves from task to task | a stack ran over its end, or a wild pointer | `ps`, column STACK; then `heapdebug` |
| `A stack overflow in task x` | that task's stack | what did your change put on it? |
| the next function's name under `abort` | the return address lies one past the end | the real caller is the function **before** it in `nm -n` |
| `Illegal instruction` in ordinary code | the code itself was overwritten | a memory bug, not a compiler bug |
| `other-wdt`, `int-wdt` | something held a core with interrupts off | the serial console has the trace |

Only the serial console shows a panic's own text. Start `tools/serlog.sh <port> <file>` before you reproduce it. One
reader for each port: a second one steals half of the bytes.

## Hangs

1. `ps`: state `B` waits, `r` and `R` run. Which task should have woken it?
2. `sudo kstack <pid>` prints the addresses on its stack, for `addr2line` as above.
3. A program: `strace -f <program>`. Its last line is the call it waits in.
4. On the S3, apps that hang one after the other are the result of an earlier crash that kept a lock. Restart the board,
   and look at the **first** failure.

## Slow

- Say what you measured, how often, and the spread, not only the mean. One stall of 2 s hides in an average.
- `ps`: columns PRI and CORE, then `top`. Is something more important running?
- Not within 40 s of a flash, not while the computer compiles, and not with the other board's suite running.
- `docs/PROFILING.md` before you optimise. Count, then change.

## Wrong results from libc or a system call

Run the same C test on Linux:

```bash
docker run --rm -v "$PWD":/w -w /w alpine sh -c 'apk add -q gcc musl-dev && gcc -Wall -o tl t.c && ./tl'
```

If Linux does the same, espix is right. For a command, `debian:stable-slim` has the usual ones (Alpine's are BusyBox's).

## Something that fails once in many runs

- Do not explain it: **count it**. So many of so many runs, before and after the change, with the same load.
- A short clean run proves little. Something that fails 1 time in 20 needs about 60 clean runs.
- First add counters that would prove your idea wrong. A story that explains everything is still a guess.
- Log lines change the timing and can hide the fault. Prove a fix on a build without them.
- "It passes alone" is not an excuse. Name what it shares with its neighbours, or report it as unexplained.

## Leaks

Repeat the action in rounds and read `free` after each. Growth that stops after some rounds is a cache. The same amount more
every round, after 30 rounds too, is a leak.

## Reporting a cause

Say which of these it is: **shown** (the fix makes it go away, and taking it out brings it back), **likely** (the evidence
fits), or **a guess**. Never write the third as the first.
