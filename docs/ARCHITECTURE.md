# espix architecture

Why espix is built the way it is: its structure, the decisions behind it, and
the platform rules it has to respect. [ROADMAP.md](ROADMAP.md) has what is
next, [KNOWN-ISSUES.md](KNOWN-ISSUES.md) what is wrong now, and
[UPSTREAM.md](UPSTREAM.md) the defects that belong to ESP-IDF.

Targets: the **ESP32-S3** (Xtensa, no MMU) and the **ESP32-S31** (RISC-V, Sv32
MMU), on **ESP-IDF v6.1.1**.

- [Component graph](#component-graph)
- [How espix differs from Unix](#how-espix-differs-from-unix)
- [Decisions](#decisions)
- [Crashes](#crashes)
- [The SSH server](#the-ssh-server)
- [Beside Linux on the same chips](#beside-linux-on-the-same-chips)
- [Platform rules](#platform-rules)

## Component graph

`main` owns the init order; nothing else knows it. That is what keeps the graph
acyclic — otherwise a "kernel" component that boots everything would depend on
the commands, while the commands depend on the kernel.

```
espix_kernel     klog ring (dmesg), version, uptime — no espix dependencies
    ↑
espix_fs         LittleFS as /, path resolution, rm -rf
    ↑
espix_shell      sessions, command registry, dispatch, console transport
    ↑
espix_proc       process table, ELF exec
    ↑
espix_fault      panic interception and the post-mortem
    ↑
espix_ota        A/B updates: slots, the passive-slot write, the manifest
    ↑
espix_cmds       the actual commands
    ↑
  main           app_main = a table of what starts, in order
```

Each component has one start function, and registers what it has to do at
shutdown itself (`espix_shutdown_add()`). No step waits for hardware or a network:
Wi-Fi, Ethernet and Thread start on a thread of their own, and so does the serial
console's shell. `app_main` ends once the image is confirmed.

`espix_net` sits outside this chain, as do the components that grew on top of
it since — SSH, USB, display and the desktop on LVGL, services, packages — and `espix_tty`, a leaf the shell, the
process layer and SSH all build on. The arrows above are the core whose
order must stay acyclic, not the whole tree.

## How espix differs from Unix

What follows is not a list of missing calls. It is a handful of structural
choices, and most of what surprises a Unix user follows from one of them.

### One address space, unless the chip has an MMU

The S3 has no MMU. An app is loaded into the kernel's own address space and
shares it, so there is no isolation and no `fork()`, as on nommu Linux. The S31
has an Sv32 MMU, and a POSIX app runs there in U-mode, in an address space of
its own, with `fork()` ([USER-MODE.md](USER-MODE.md)); an M-mode app on the S31
shares the kernel's as on the S3. The ELF loader has to disable memory
protection (`CONFIG_ESP_SYSTEM_MEMPROT_FEATURE=n`) because it writes a relocated
image and then executes it, as Espressif's own loader examples do.

Without an MMU, running code is trusted code, compiled by whoever flashed the
board. Permissions, `confine` and setuid are **guardrails against mistakes**,
not a sandbox; a wild write can corrupt the kernel. The one boundary that is
real there is the ELF loader's export table: an M-mode app can call only its own
code, `/lib/libc.so`'s, and what espix publishes to it
([ROADMAP.md](ROADMAP.md#the-app-abi)); [POSIX.md](POSIX.md) tracks the surface
against Unix.

A fault in an app ends that app, not the board, with an MMU or without:
[Crashes](#crashes) has what is caught and what is not.

### Tasks are not processes

FreeRTOS tasks are what the scheduler runs. espix adds a process table on top:
a session's shell is a process, and an app or command it starts is its child, a
job of its own (a process group, which is what Ctrl-C reaches) in the shell's
session; only the shell builtins (`cd`, `fg`, `echo`...) run on its task.
A command is also a program in `/bin`, though it is a function of the kernel:
started by its path or an `exec`, it runs as the process that asked, on its
descriptors, directory, environment and identity, with nothing to load
(`espix_proc/kcmd.c`). It holds kernel locks, so a signal asks it to stop and
never deletes it.
espix's own tasks are processes too: the unit supervisor is `init`, pid 1, and
the rest start through `espix_kthread_start()` as kernel processes or threads
of one -- an SSH connection is sshd's child, becomes the shell at login, and
its socket reader is its thread. Only IDF's own tasks have no pid. An
app is entered directly — `espix_proc` calls the ELF entry itself, which also keeps the
return value the loader's request wrapper discards.

Two Unix mechanisms are reshaped by having no scheduler you can stop:

- **An M-mode app takes a signal when it calls in.** A handler runs at a
  delivery point — the blocking calls espix publishes — in the process's own
  task, so a pure compute loop never sees one; `espix_sigcheck()` exists for
  it, and `kill -9` is the answer for somebody else's binary. A U-mode app (S31)
  takes one at any instruction. A signal wakes only a wait that is waiting for
  one (task notification index 1), never a lock or a join: IDF's lock calls do
  not check that the take succeeded, so a woken lock wait runs on without the
  lock. SIGSTOP parks a process *in itself*, because suspending it from outside
  would freeze whatever mutex it held.
- **`kill <pid>` insists** with a program that leaves SIGTERM at its default —
  a two-second grace, then SIGKILL — because a compute loop never sees the first.
  One that catches or ignores it is left to that. Any signal but SIGSTOP lifts a
  stop, and a user signals only their own processes.
- **A session's programs end with it.** When its client leaves or its window
  closes, they get SIGHUP, the same grace, then SIGKILL.
- **A kill waits while its target holds what others need**: a filesystem call,
  or the lock of the allocator (`espix_proc_nokill_enter()`).

Not every process is an app. espix's own code runs as one too
(`espix_proc_spawn_fn()`): a unit's daemon, a command, a session. A pid is
identity, not authority. Only an app is ever deleted from outside; espix's own
code holds kernel locks by design, so a stop is a request it answers, SIGKILL
included. Some tasks stay out of the table for good: the reaper, which frees
the stack of a task that ended itself; the klog flusher and the supervisor,
whose death is the system's; the panic path; and the tasks ESP-IDF owns.

A process's working directory is its own, and its credentials are copied from
the session at spawn (following the session's pointer would be a
use-after-free, because a backgrounded process outlives the frame that holds
it), or from the parent at fork. Every thread of a process shares them, and
`setuid`, `setgid` and `setgroups` change them for all of it. A finished process
leaves an entry in a ring of eight, separate from the live table
(`ESPIX_PROC_DONE_MAX`), which `ps` shows until it wraps. A status its parent has yet
to wait for moves to a list instead of being written over, so none is lost.

### The filesystem is a VFS with espix's own rules

Every file call goes through ESP-IDF's VFS. Linux and NuttX both check
permissions in the VFS rather than in each filesystem, and that is the shape
espix needs for a further reason: if a filesystem registers at the root, an
app's `fopen()` reaches it with no espix code on the path, so checks placed in
the commands can be stepped around. espix therefore registers its own VFS at
`""`, mounts LittleFS beneath it, and keeps one check (`espix_fs_access_check()`)
above every mount. Paths are real — `/bin/hello`, `/etc/hostname`; `/dev` is a
table espix answers for itself — and the layer below is reached **by pointer,
not by path**, so there is no second name such as `/.lfs` under which the checks
disappear.

### Modes and owners: the filesystem first, then the mount, then a rule

LittleFS keeps no permission bits but does carry user attributes, so a mode and
an owner can be stored there. A volume that keeps no metadata of its own (FAT)
has exactly one owner — whoever mounted it — and reports that through `stat`;
`mount -o uid=,gid=`, or the `/etc/fstab` row that mounted it, sets it. What is
left is the part a Unix reader should carry away: **every rootfs entry stores its
mode and owner**, as a littlefs attribute. A file or directory a process creates
gets its creator's ids and its `open(2)` or `mkdir(2)` mode through a `022` umask;
`chmod` and `chown` change them, and executable means the mode says so. An entry
with no record -- a freshly flashed image, or what espix writes for itself -- is
answered by a rule until the boot pass stores it: it belongs to the account whose
home contains it, longest home winning, and to root otherwise; directories are
`0755` (`/tmp` is `01777`), a file whose first bytes are the ELF magic `0755`,
and everything else `0644`. Every directory on a path needs its `x`, checked as
the path is resolved, so a `0700` home hides all that is in it. A volume that
keeps no metadata refuses `chmod`. `root` on the console and `esp` over SSH are the two identities, and
all nine mode bits are stored and shown, with setuid a guardrail on the S3 and a
boundary only where an MMU exists.

### A session is a transport; the shell is one dispatch

The serial console, an SSH session and a VNC terminal are the same shell: one
command registry and dispatch, with a session supplying `{read_line, write, cwd}`.
Between each transport and whatever reads it is the session's tty
(`components/espix_tty`), as on Linux: its line discipline does echo, line
editing and the signal keys, which go to the foreground group; a background
group's read stops on SIGTTIN; and an app's fds 0-2 are it, termios and window
size included. An exec without a pty gets a pipe instead. Redirection is
handled once in dispatch rather than per command, and a pipe is a
StreamBuffer whose writer fails once its reader's command has returned. ESP-IDF's `esp_console_run()` is not used because it copies every
line through one shared static buffer and is not reentrant — invisible with one
console, corruption with two; only its reentrant pieces are reused.

Two output rules are load-bearing. Kernel messages go to the console itself, via
a bare `printf()`, while command output goes to the invoking session, so kernel
output never splats a remote prompt — the Linux arrangement, and not something
to "fix". And an app's own `printf()` writes to its task's stdio, which espix
rebinds per task, because SSH channel data has to be framed and encrypted rather
than written to a raw socket.

The network layer is deliberately thin: `esp_netif` provides interfaces,
addresses, DHCP and DNS, and `espix_net` maps them to Linux names (`wlan0`,
`eth0`, `usb0`, `lo`) so `ip`, `ifconfig` and `route` render one table.
[ROUTING.md](ROUTING.md), [USB-NETWORKING.md](USB-NETWORKING.md) and
[NFS.md](NFS.md) own the rest.

### Memory is a pool, not a hierarchy

There is no swap and no overcommit. Internal RAM and PSRAM are fixed pools, and
what boot does not claim is all there will be; the display is the claim to
watch. An app's allocations come from a private PSRAM region of its own,
registered when a request cannot otherwise be served and freed whole when the
process exits **or is killed** — the alternative was an app's `malloc()` being
the firmware's, so nothing could give it back.
[APP-MEMORY.md](APP-MEMORY.md) is the owner.

## Decisions

Settled; revisit only with a measurement.

- **An app carries its own libc, and the kernel publishes an allowlist.** libc
  is `/lib/libc.so` (on the S3 its per-process part is linked into the app), so
  the kernel publishes only OS calls: memory, threads, signals, the screen,
  sound, and IDF's drivers for an IDF project. Each name is typed in, never
  generated from the firmware's symbols: without an MMU the names an app can
  call are the boundary.
- **Linux's observable behaviour is the target for syscalls**, not its
  isolation: on the S3 an app shares the address space and can corrupt the
  kernel.
- **Per-process ownership comes first.** What a process holds — its memory,
  descriptors, threads, surfaces, the screen — is recorded against it and given
  back however it ends, before anything is built that depends on it.
- **PSRAM is the default; internal RAM is the exception**, and each exception
  carries its reason: realtime, DMA, or code that must run while the cache is
  off. `espix_malloc()` gives PSRAM and NULL when it is full, so what fills it takes
  nothing from WiFi. `espix_any_malloc()` goes on to internal RAM, for what must work
  even then: a login, a command, a program's start. On a board without PSRAM both give the
  memory there is (`espix_kernel/include/espix_mem.h`).
- **A signal's default action terminates for real**, by deleting the task
  rather than setting a flag the app must poll, so `kill` works on a busy loop
  that installed no handler.
- **FreeRTOS's idle tasks are left alone.** FreeRTOS frees a deleted task's TCB
  and stack; espix's reaper frees what the process held. The task watchdog
  watches IDLE for 60 s and reports without panicking.
- **`fork()` only where there is an MMU.** U-mode apps on the S31 have it on
  copy-on-write; the S3 has `vfork()`, `posix_spawn()` and `daemon()`, which
  are what pipes, services and a shell need.

## Crashes

| What faults | What happens |
|---|---|
| a U-mode app (S31) | a signal: its handler runs, or that app ends ([USER-MODE.md](USER-MODE.md#faults)) |
| an M-mode app, on either chip | the same, by `espix_app_fault()` (`espix_proc/app_fault.c`); a thread's fault ends its whole process |
| the kernel | a reboot: the task may hold the heap's lock, a driver's or a filesystem's |

**An M-mode app's fault** resumes as task code when it is a load, store, fetch,
alignment, illegal-instruction or divide fault, outside a critical section and an
interrupt. It is reported, with whether it was in the app's code or the kernel's; the
app's handler may `longjmp` out, and without one the process ends with 128 + the
signal. Xtensa reaches it through the exception table (`xt_set_exception_handler`),
RISC-V through a wrap of the vectors' panic entry.

What an app wrote before it faulted is not undone, nor is a lock its task held inside
the kernel. A blown stack, and on Xtensa a `break` (`__builtin_trap()`), still reboot.

**A kernel fault** goes through a hook on the panic path
(`-Wl,--wrap=esp_panic_handler`): it keeps the core, exception, address, task and pid
in memory that survives the reset, then lets ESP-IDF's handler write the core dump and
restart. The next boot says so on the console and in `dmesg`:

```
espix: fault: previous boot: fault in task 'main' at 0x4200f226 (StoreProhibited), core 0
```

[DEVELOPING.md](DEVELOPING.md#when-something-crashes) has the commands.

## The SSH server

espix has its own (`components/espix_ssh`). The one on ESP-IDF's component registry
is GPL or commercial, which would have decided the licence of every firmware built on
espix. Mbed TLS is linked already and covers most of the protocol;
[Monocypher](https://monocypher.org) adds X25519 and Ed25519.

| | |
|---|---|
| Key exchange | `curve25519-sha256`, with strict key exchange against Terrapin (CVE-2023-48795) |
| Cipher, MAC | `aes256-ctr`, `hmac-sha2-256-etm@openssh.com` |
| Host keys | `ssh-ed25519`, `ecdsa-sha2-nistp256` |

One algorithm for each job leaves little to negotiate, and little to get wrong.

**It has not been audited.** That is a fair trade on a home network and a bad one on
the internet, so do not forward its port. The host's private keys are plain files on
the flash: whoever can read the flash can pose as the board.

## Beside Linux on the same chips

Linux itself now runs on the [S31 and the P4](https://github.com/GrieferPig/esp32-s31-p4-linux),
and on the [S3](https://github.com/paulneja/Waiti-Linux). espix takes another road:

- It stays on ESP-IDF, so Espressif's drivers for WiFi, Bluetooth, Thread, USB, audio
  and graphics are there to use, and one kernel serves chips with and without an MMU.
- The kernel and the apps share both cores.
- Linux's system calls are the interface, so a program is recompiled, not rewritten.

What it gives up is Linux's own drivers, modules and ready-made packages.
[USER-MODE.md](USER-MODE.md#beside-an-s31-linux-port) compares the two on the S31 in
detail.

## Platform rules

Where ESP-IDF, FreeRTOS and the chips differ from what a POSIX or a vanilla
FreeRTOS habit expects. Each cost espix a bug. Paths are ESP-IDF's unless they
say otherwise; the S31's own are in [USER-MODE.md](USER-MODE.md), USB's in
[USB-HOST.md](USB-HOST.md).

### Memory, cache and DMA

- `MALLOC_CAP_DMA` excludes PSRAM: ask for `MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA`,
  only where `SOC_PSRAM_DMA_CAPABLE`. DMA descriptors never live in PSRAM
  (`MALLOC_CAP_DMA_DESC_AHB`/`_AXI`).
- A cache sync needs the address **and the size** aligned to a line, and the
  line size is a query (`esp_cache_get_line_size_by_addr()`). An unaligned
  write-back discards whatever shares the last line, which surfaces later as a
  heap assert in another task. Invalidate refuses
  `ESP_CACHE_MSYNC_FLAG_UNALIGNED` (`esp_mm/esp_cache_msync.c`).
- IDF's AES and SHA drivers sync the cache over any PSRAM buffer
  (`esp_aes_process_dma()`, `esp_sha_dma_process()`), so a PSRAM packet buffer
  takes on both rules without calling the cache API. Their DMA threshold is
  256 bytes on the S3, 512 on the P4 and 128 elsewhere.
- On the S3 only PSRAM is cached; on the P4 internal RAM goes through L1 too
  (`SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE`), so "internal RAM needs no sync" is
  false there. The S2 and S3 have no bounce path for unaligned crypto DMA.
- The S31 has a 32 KB two-way I-cache per core and one 64 KB two-way D-cache
  the cores share, 64-byte lines, with no L2; its 512 KB of SRAM is not cached.
  PSRAM has an uncached alias at `0xC000_0000` (flash at `0xA000_0000`),
  slower and data-only. The TRM does not say whether DMA is coherent, so sync
  explicitly (TRM v0.2, System and Memory).
- "IRAM" is internal RAM addressed as code. `idf.py size`'s IRAM row is a full
  16 KB slice; the DIRAM row's "remaining" is the heap, so code moved to
  internal RAM is heap given up.
- `IRAM_ATTR` in a loaded app does nothing: the loader puts every section in
  PSRAM (`esp_elf_malloc()`), and the app's link folds `.iram1` into `.text`.
- A task stack in PSRAM needs `xTaskCreateStatic()` and
  `CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM`, and that task may not use WiFi
  or Bluetooth. Deep sleep asserts on a PSRAM stack (`sleep_gpio.c`), and
  anything that maps flash while reading it (`coredump`, `upgrade`) needs an
  internal one (`espix_cmd_t.internal_stack`).

### Flash

- A flash chip that erases cannot be read. By default IDF turns the cache off for
  that time, which stops every other task and makes cache maintenance fault. Each
  target avoids it in its own way:
  - **The S31 runs the kernel from flash**, at 120 MHz on four lines, with
    `CONFIG_SPI_FLASH_AUTO_SUSPEND`: the controller suspends the erase whenever
    the cache has to read. It needs a flash chip that can (the `get_caps` of IDF's
    `spi_flash_chip_*.c`), and the cores' bus timeouts off
    (`espix_kernel_early_init()`).
  - **The S3 copies `.text` and `.rodata` to PSRAM** at boot
    (`CONFIG_SPIRAM_XIP_FROM_PSRAM`), as its board's Boya chip cannot suspend.
    PSRAM's total drops by the image's size when it has taken. That holds only
    while no flash mapping is live at all: one mapping never unmapped sends every
    later write back to the cache-off path (`spi1_start()`,
    `flash_mmap_remain()`). `free` prints `flash mmap: none live`, and
    65-flashstall asserts it.
- Clearing `CONFIG_SPIRAM_XIP_FROM_PSRAM` leaves the two options it selects set;
  `MMAP_EXECUTABLES_FROM_FLASH` (`flash_mmap.h`) is what decides.
- An `ESP_INTR_FLAG_IRAM` handler survives a flash write only if everything it
  calls and reads is in internal RAM.

### FreeRTOS and tasks

- `xTaskCreate()` takes a stack size in bytes, not words.
- The task watchdog watches IDLE: "triggered ... IDLE0" means something held
  that core for the whole timeout. IDLE also frees deleted tasks, so starving it
  delays that. espix counts triggers through the weak
  `esp_task_wdt_isr_user_handler()` (`uptime` shows them); the backtrace goes
  only to the UART.
- `vTaskDelete(other)` runs the victim's teardown on the caller, or on IDLE if
  the victim is running, and it is not SIGKILL: a FILE lock the task held stays
  held, a mutex it held is poison (priority inheritance walks the freed TCB),
  and a task blocked in lwIP leaves a dangling netconn. Stop at the syscall
  boundary (`espix_proc_stopping()`), and mark a dead holder's lock orphaned
  rather than wait on it.
- `xTaskAbortDelay()` ends any wait, a mutex included, and IDF's waits mostly do
  not check: wake a task with a notification on an index of its own
  (`ESPIX_NOTIFY_SIG_IDX`).
- A `FromISR` notify called from a task can strand the woken task on the other
  core's pending list (`vTaskGenericNotifyGiveFromISR`). From a task, use the
  task call, outside any critical section.
- A `TaskHandle_t` is the TCB's address and gets reused: never keep one across a
  task's life.
- `xSemaphoreCreateMutex()` allocates, so a lazily created mutex is a static one
  created inside a critical section.
- An atomic on a word in PSRAM is IDF's emulation on the S3, under a lock, but
  `__atomic_store_n()` on it is still a plain store, which a change under way on the
  other core undoes: give such a word its new value with an exchange
  ([UPSTREAM.md](UPSTREAM.md)).
- ROM entry points (`ets_*`) take no locks: `esp_core_dump_image_check()` resets
  the SHA peripheral under whoever is using it.
- A command's stack use is part of its contract. Every SSH command runs on
  `sshd:conn`'s stack, and `sudo` re-enters the shell there; the USB attach hook
  runs on `usb:work`'s; `main`'s 8 KB is nearly full at boot. `ps`'s STACK
  column is the high-water mark: read it before and after.

### VFS and libc

- A VFS descriptor is a byte (`local_fd_t` is `uint8_t`), so espix's files
  are 128-223 and its `/dev` and `/proc` files 224-255.
- Open files are in Linux's two parts: a `file_t` for each open (`vfs.c`), and
  one `node_t` for the file (`node.c`), which has it open below once. LittleFS
  and FatFs give two opens of their own a view each, and the last to close wins.
  A file is closed below for the moment its name changes, and a removed one
  waits in `.unlinked` at the top of its mount for its last close. An open by
  another of a file's names joins its node by number.
- The kernel's `st_ino` and `d_ino` have 16 bits of a file's number. Compare
  `espix_fs_ino()`, which has 64, with `st_dev`, the mount. A file of LittleFS or
  FAT is numbered by a hash of its path.
- What `stat()` said of a path is kept (`names.c`: 256 paths in PSRAM, one that is
  not there included), since LittleFS walks from the root for each lookup, 4-10 ms
  a time. Whoever changes a file calls `espix_names_forget()` once the change is
  made; a new way to change one has to. FAT is left out, where one file answers to
  many spellings, and so is a file with more names than one. `testapp names` checks it against random changes.
- File locks (`locks.c`) are a list on the file's `node_t`, so every open of the
  file sees them and they go with its last close. The owner is a pointer: the
  process, or the `file_t` for `flock()` and the `F_OFD_` commands. The filesystem
  below knows nothing of them. `testapp locks` is one source with a Linux program
  (`tests/app/locks.c`), which is where its answers come from.
- `/run` is memory (`mem.c`), and `/dev/shm` a link into it. A file there is
  nothing but its pages (`pages.c`): its `node_t` takes them at the first open and
  gives them back at the last close, so a mapping shares them and none is ever
  copied or written back.
- The descriptor table is `FD_SETSIZE` wide (128, set in `CMakeLists.txt`), at 3
  bytes an entry. lwIP keeps the top `CONFIG_LWIP_MAX_SOCKETS` of it, so raising
  the socket count leaves fewer for files and pipes.
- A VFS registered without a path receives no paths
  (`LEN_PATH_PREFIX_IGNORED`); `esp_vfs_unregister_fd()` frees only entries
  registered `permanent`; `local_fd` is opaque and handed back verbatim.
- The longest prefix wins, so IDF's own `/dev/null` would shadow espix's root:
  `CONFIG_VFS_INITIALIZE_DEV_NULL=n`. `esp_vfs_opendir()` stamps `dd_vfs_idx`
  into the `DIR` it returns, so a synthetic one starts with a real `DIR`.
- picolibc's `strerror()` is newlib's text ("Connection already in progress"
  for EINPROGRESS, "Not owner" for EPERM): compare numbers.
- `fwrite()` succeeds into the buffer; the write's result is `fflush()`'s or
  `fclose()`'s.
- Never `longjmp` out of a `funopen()` callback: the FILE's lock is held.
- `esp_rom_crc32_le(0, buf, len)`, with no inversion at either end, is the
  ordinary CRC-32 that GPT uses.

### Crypto

- A PSA key id is an id: freeing the struct that holds one leaks the key;
  `psa_destroy_key()` it on every exit path.
- `psa_hash_setup()` and `psa_hash_clone()` allocate internal DMA memory on
  every call, so espix's PBKDF2 drives the SHA peripheral itself.
- mbedtls's X25519 takes 70 to 140 ms a multiply, and it has no Ed25519; sshd has
  both from Monocypher (`components/monocypher`), at 10 to 18 ms.

### Build and configuration

- An existing `sdkconfig` wins over `sdkconfig.defaults*`: change the
  generated `sdkconfig.<target>` and regenerate the defaults from it
  (`idf.py save-defconfig`). Suites read settings back from the device.
- An unset Kconfig bool is `n`, so name the opt-out (`ESPIX_KLOG_QUIET`), not an
  opt-in a failed regenerate would turn off.
- The compile-time log maximum is DEBUG, so `log <tag> debug` reaches IDF's
  DEBUG lines; espcoredump is compiled at the default level and the WiFi
  driver's level is set back, because both read the maximum as a level.
- The panic wrap (`--wrap=esp_panic_handler`) needs `WHOLE_ARCHIVE` on
  `espix_fault` or it is dropped silently, and its handler is not IRAM-safe
  (`CONFIG_ESP_PANIC_HANDLER_IRAM` stays off; `fault.c` has an `#error`).
- A patch hook run at configure time is not rerun by the build:
  `CMAKE_CONFIGURE_DEPENDS` names the files it owns, and every patch script is
  idempotent and checks its anchors.
- Code built outside IDF takes IDF's `-march` and its `-mno-cm-*` flags.
- `idf.py` is often a shell function; the Makefile calls `tools/idf.sh`.

### Debugging

- A panic's cause and a watchdog's backtrace appear only on the serial console:
  run `tools/serlog.sh` before reproducing. Keep one reader per port; macOS
  splits a `cu.*` device's bytes between readers (`tools/port-holder.sh` says
  who holds it).
- "CacheError" is seven faults, and "Cache disabled but cached memory region
  accessed" is only the fallback; the specific one is printed to the UART and
  stored nowhere. A core dump's `exccause 71` is `PANIC_RSN_CACHEERR` + 64.
- `make coredump` reads the partition at 115200 and decodes from the file. A
  second crash overwrites the first dump.
- In a boot loop, read the first fault; frames below `|<-CORRUPTED` are gone.
- A place that looks POSIX-shaped and is not carries an `ESPIX_NOT_POSIX:`
  comment; `grep -rn ESPIX_NOT_POSIX components/` lists them, and
  [POSIX.md](POSIX.md#deviations) has the table.
