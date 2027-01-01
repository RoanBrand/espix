---
name: espix-kernel
description: Write or change espix's kernel code (components/, main/, user/) - memory, stacks, tasks, locks, signals, files, lwIP - with step-by-step recipes for a new shell command and a new system call, and the mistakes that crash a board later.
---

# Kernel code

There is no protection inside the kernel: one bad write crashes something else, later. Read
[ARCHITECTURE: Platform rules](../../../docs/ARCHITECTURE.md#platform-rules) for the part you touch.

## Memory

Internal RAM is scarce, 100 to 150 KB free, and WiFi, DMA and every login live in it. PSRAM is plentiful and slower.
Use `espix_mem.h`:

| For | Use |
|---|---|
| nearly everything | `espix_malloc`, `espix_calloc`, `espix_realloc`: PSRAM, NULL when that is full |
| what must work even then: a login, starting a program | `espix_any_malloc` and its kind |
| DMA buffers and descriptors, data an interrupt touches with the cache off | `heap_caps_malloc(n, MALLOC_CAP_DMA \| MALLOC_CAP_INTERNAL)`, with the reason in a comment |
| a table or buffer that is too large without PSRAM | `ESPIX_SIZE(with_psram, without)` |

- **Plain `malloc()` under 16 KB takes internal RAM.** Anything for each process, file or connection uses `espix_malloc()`.
- Check every result. Running out of memory is normal here: give an error, do not crash.
- Memory for something rare is allocated for that moment and freed. No permanent buffer "in case".
- `free()` frees all of them.

## Stacks

- A stack is 3 to 12 KB and never grows. **No array over 256 bytes as a local variable**: allocate it.
- Overflowing one does not stop there. It damages the memory beside it and crashes another task.
- `ps` shows each task's highest use in the column STACK. Look before and after, when you made a call chain deeper.
- A command runs on its caller's stack: over SSH, on the console, in a service. The smallest counts.

## Tasks and waiting

- Start a kernel thread with `espix_kthread_start()` (`espix_task.h`), not `xTaskCreate()`.
- Never delete another task. Ask it to stop, and wait until it says it has.
- No polling loop where a notification, a queue or a semaphore can wake you. A loop that must poll sleeps.
- An `esp_timer` callback never takes a lock, opens a file or waits: all timers share its task. Post the work elsewhere.
- A FreeRTOS mutex is unfair: a task that gives and retakes it in a loop starves the others for seconds.
- `__atomic_store_n()` on a word in PSRAM can get lost on the S3. Use `__atomic_exchange_n()`.

## Signals and waiting, above all on the S3

There a signal's handler, and even the end of the process, run **inside** `espix_sigcheck_*()`. That call may never
return. So before it: hold no lock, be on no list, own no socket or memory that only you would free. Afterwards look at
your condition anew. `components/espix_proc/unix.c` and `umode_futex.c` are examples. Changes here need somebody who knows espix:
say so in your report.

## Files

- Paths inside the kernel go through `espix_fs_*` or plain `fopen()`/`open()`. Permissions are checked there, so never go
  around it.
- **Whoever changes a file's size, mode, owner or existence calls `espix_names_forget()` after the change**
  (`names.c` remembers what `stat()` said).
- `fwrite()` succeeds into a buffer. The real result is `fflush()`'s or `fclose()`'s.
- A full disk is normal. Write to a new file, check, then `rename()` it over the old one.
- A file with a secret: call `espix_fs_ensure_mode()`. The mode you give `open()` is not kept in the kernel.

## Network

- **Raw lwIP calls (`netif_*`, `ip_*`, `tcp_*`, `udp_*`, `wireguardif_*`) run on lwIP's own task only**, through
  `esp_netif_tcpip_exec()`. From another task they work for weeks and then crash. Sockets and `esp_netif_*` are safe.
- There are 40 sockets for the whole board. A server takes few, and lets the rest wait in `listen()`.

## The two chips

- `#if CONFIG_ESPIX_UMODE` is the S31's MMU; `CONFIG_IDF_TARGET_ARCH_XTENSA` and `..._RISCV` are the processors;
  `CONFIG_SPIRAM` is PSRAM. Ask for the property you need, not for a chip's name.
- On the S31, memory of a program is another address space: use `espix_um_copyin()` and `espix_um_copyout()`, never the
  pointer itself. These exist on the S3 too, so one source serves both.

## Recipe: a shell command, or an option for one

1. Find the group: `git grep -n '.name = "head"' components/espix_cmds`. `cmd_text.c` is a good example.
2. Write `static int cmd_<name>(espix_session_t *s, int argc, char **argv)`, and add a line to the table at the end of
   the file, with `.help` and `.usage`.
3. Print with `espix_printf(s, ...)` and `espix_puts(s, ...)`, errors with `espix_eprintf(s, ...)`. Never `printf()`: it
   writes to the board's serial port, and an SSH user sees nothing.
4. Open an operand with `espix_cmd_open()`; without one, read `espix_cmd_stdin()` and give it back with
   `espix_cmd_stdin_done()`. That makes pipes work.
5. A loop asks `espix_shell_stopping(s)`, or Ctrl-C does nothing.
6. Exit statuses are Linux's: 0, 1 for "no" or a failure, 2 for wrong use. An unknown option is named and gives 2.
7. Compare with Linux: the same input to both, `diff` the output. Then add checks to the suite that covers the command.
8. `git grep -n <name> docs/POSIX.md docs/USING.md`, and correct what changed.

## Recipe: a system call

First be sure it is missing: `strace <program>` on the board prints `-1 (Function not implemented)` for it. Then look for
it: `git grep -n <name> -- user components/espix_proc`. `git show 8a765b1a`, "fs: fchdir()", is a whole one.

1. `components/espix_proc/include/espix_syscall.h`: a line in `ESPIX_SYSCALLS_LINUX`, with Linux's number for **rv32**
   (asm-generic), its arguments in the comment.
2. `components/espix_proc/umode_sys.c`: `static int32_t um_sys_<name>(um_call_t *c)`. It returns the result or `-errno`.
   Arguments are in `c->a[]`. Pointers go through `espix_um_copyin()`/`copyout()`.
3. `user/libespix/`: the C function, over `espix_ret(espix_sys1(...))`, in the file with its relatives. Declare it in
   `user/include/` if the C library's headers do not.
4. `python3 tools/syscalls.py --write`. It checks the number, and writes the table in `docs/POSIX.md`.
5. `tools/build-libc.sh esp32s31 --update-exports`, then build for both chips.
6. A check in `tests/app/` that also compiles and passes **on Linux**: run it there first, in Docker. `tests/app/links.c`
   shows the form. Then count it in its suite.

Never change or reuse a number, and never change the arguments of a call that exists: programs already built use them.
