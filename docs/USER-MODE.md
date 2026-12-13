# User-mode apps on the S31

On the ESP32-S31 an app can run in RISC-V user mode, in an address space of its
own. The S3 keeps M-mode apps only; [the S3](#the-s3) says what the two builds
share. Spike measurements are in [ROADMAP.md](ROADMAP.md#processes).

## Why

An M-mode app shares the kernel's privilege and address space
([ARCHITECTURE.md](ARCHITECTURE.md#there-is-no-mmu-so-there-is-one-address-space)),
so:

- a wild write corrupts the kernel, and a fault in a kernel call can leave a lock
  held;
- a signal handler runs only when the app calls in, and SIGSTOP parks a process
  in itself, because at any other moment its task may hold a kernel lock;
- `fork()` is impossible;
- stacks are fixed, and memory an app reserves is memory it holds.

The S31 makes the boundary cheap: 37 cycles from `mret` into U-mode to the trap
back, 32 for a page fault, 11 for a TLB miss, and ASIDs that work.

## The shape: M for the kernel, U for apps

FreeRTOS, ESP-IDF, the drivers and espix run in M-mode. Apps run in U-mode.
S-mode is not used: it would need a translated kernel and a call boundary between
espix and IDF around every driver, to buy only what a software page walk gives.

## Address spaces

**One Sv32 table per process.** A thread runs with its process's `satp`; espix's
own tasks run in M-mode, where `satp` does not apply.

**Every app is linked at the same virtual addresses**, as a static executable is
on Linux:

| range | what |
|---|---|
| `0x00010000` up | the image: text, rodata, data, bss |
| above the image | the heap, grown by `brk` |
| below `0x6C000000` | `mmap`, and kernel memory lent to the app (a gfx surface), growing down |
| `0x6C000000`-`0x70000000` | shared libraries, each at one base in every process |
| `0x70000000`-`0x7f800000` | 31 thread stacks of 8 MB, an unmapped page at each end |
| below `0x80000000` | the main thread's stack, 8 MB |

**Frames are 4 KiB of PSRAM, carved from 256 KiB chunks of the heap.** A 4 KiB
block aligned to 4 KiB leaves the heap's header in the page before it, so frames
allocated one by one cost two pages each and an app could map only half of what
was free. A chunk is smaller when the heap has no room for a whole one, and goes
back when its last frame does. Each frame counts the tables mapping it.

**Pages are mapped when touched.** Every range is a region: the image's and its
libraries' segments, bss, the heap, the stacks and each mapping. A page read before it is written is
one zero frame, shared read-only; the first write, by the app or by a syscall
copying into its buffer, gives it a frame of its own. Memory reserved and never
written costs nothing: a 4 MB `malloc` with 64 pages touched costs 256 KB. The
heap grows by `brk` up to `0x60000000`, and shrinking it frees its frames. Only
the pages that hold the file's bytes are loaded at exec. A process's resident
pages, the zero frame and lent memory aside, are its `HEAP` in `ps`, and
`/proc/meminfo`'s `UserMem` and `UserShared` count them over all apps.

**Tables live in PSRAM.** The walker reads through the D-cache, so a PTE write
needs no writeback. A typical app's table is 16 KiB.

**ASIDs come from an allocator**, one per live process. A switch writes `satp`
and keeps the TLB; a freed ASID is flushed on each core (`sfence.vma x0, asid`)
before reuse.

**A page that becomes executable** is written back from the D-cache and
invalidated in the I-cache (`esp_cache_msync`). `fence.i` does not clear this
I-cache.

**`cpu_apm` region 0 is open to REE.** U-mode is REE, and the region covers flash
and PSRAM; the page tables do the isolating. DMA goes through `hp_apm`, which
stays as it is.

**Apps always load into RAM.** A littlefs file is neither contiguous nor
page-aligned, so it cannot execute in place; with the MMU, loading means mapping
what is touched. Running the *kernel* from flash is a roadmap item.

## Copy-on-write and shared text

**A page its region lets the app write but its PTE does not is copy-on-write.**
A write faults; the kernel copies the frame for the writer, or makes it writable
when the writer's table is the only one mapping it. The zero frame is always
copied, and a shared mapping's page never is. A `fork()`'s child starts with its
parent's pages this way.

**Two instances of one program share its text.** A read-only segment that shares
no page with another is kept while a process maps it, found by its address, size
and CRC, and checked byte for byte; the next instance maps the same frames. A
process gives it up before its table goes, so the frames it names are always
mapped by someone, and a page of it written is the writer's copy. Data is each
instance's own.

## Mappings

**`mmap` takes anonymous and file memory, private or shared**, Linux's flags and
values (`user/include/sys/mman.h`), placed top-down below `0x70000000` with a
guard page between mappings:

- **A file's pages are read in as touched**, through a descriptor of the
  mapping's own, so the app may close its own. Past the file's end a page is zero.
- **A private page keeps its writes**; a shared writable one is written back by
  `msync`, `munmap` and the process's end. Two processes mapping one file each
  see their own pages until then.
- **`mprotect`** changes a range's permissions; `PROT_NONE` keeps the frame for
  when the range is opened again (a PTE software bit with V clear).
- **`MAP_FIXED`** replaces what is there, and `MAP_FIXED_NOREPLACE` refuses to,
  in the mapping range only. **`MADV_DONTNEED`** drops the pages, refilled when
  next touched. `MAP_POPULATE` maps them at once, and `mincore` says which are.
- **The brk heap and the thread stacks** are not the app's to unmap or protect.

**A `malloc` of 128 KiB or more is a mapping of its own**, as glibc's is: it costs
the pages touched, and `free` gives all of them back. `espix-cc` links
`libespix`'s allocator over picolibc's with `--wrap`, so libc's own allocations
take the same path. Doom's 6 MiB zone costs what it touches: it holds about
3.5 MB while it plays.

## Processes: fork, vfork, exec, wait

**`fork()` copies the table, not the memory.** Each page the parent maps is
mapped in the child too, read-only where it was writable, so whichever writes
first gets its own copy. A shared mapping is filled first and then mapped
writable in both, so the two see each other's writes. The child gets:
- a copy of each descriptor: a file's shares its offset with the parent's, as on
  Linux, and a socket or pipe is the same one;
- the signal actions and the calling thread's mask;
- one thread, the caller's, returning 0 from the syscall with the caller's
  registers and FPU;
- streams made from the parent's session as the parent's were, so it writes
  where the parent does.

A surface, an audio stream, the screen and a directory stream stay the parent's.

**`vfork()` lends the parent's address space.** The child runs on the parent's
table until it calls `exec` or ends; until then the parent's calling thread
waits in the syscall, and its other threads go on. The table is counted: a
parent killed meanwhile ends, and its child keeps the memory and carries on
(`uapp vforkkill`). libespix's `vfork` is a stub with no stack frame of its own,
because the child returns on the parent's stack. `posix_spawn`, `system` and
`popen` are built on `vfork`, as musl's and uClibc's are.

**`exec` replaces the image in place**: the same pid, task and descriptor table.
Every other thread ends first, as at an exit. Then the main thread jumps back to
its task's start and:
- releases the old image: its texts, table, AMO list and surfaces;
- closes the close-on-exec descriptors;
- sets caught signals back to their default;
- loads the new program.

The mask, pending and ignored signals, the cwd and the credentials stay, and a
set-id binary's owner becomes the credentials, as at spawn. An M-mode ELF needs
a task of its own size, so an `exec` of one from U-mode fails with `ENOEXEC`.
Errors (`ENOENT`, `EACCES`, `ENOEXEC`, `E2BIG`) come back before anything has
changed.

**`waitpid()` sees the caller's children**, by pid, by group or any, with
`WNOHANG` and `WUNTRACED`. Statuses are Linux's encoding: a child a signal ends
is `WIFSIGNALED`, apart from one that calls `exit(128 + n)`. A child's end
raises SIGCHLD in its parent; under `SIG_IGN` or `SA_NOCLDWAIT` nobody waits for
it. The finished list keeps eight, and a status a living parent has not taken is
the last written over. A process's children pass to init (pid 1) when it ends,
their statuses unclaimed.

**`setsid()` leaves the shell's session.** The process's streams become its
terminal's own, or `/dev/null` without one, which outlive the session, and the
session's hangup no longer reaches it. That is how a `daemon()` serves on
after the `ssh` command that started it (`32-umode`). `setpgid`, `getpgid` and
`umask` work as on Linux. The umask is per process, inherited, and applied by
every create.

**A pipe is a kernel object for both kinds of app** (`pipe.c`):
- a 4 KB ring between two descriptors;
- a read waits for data or the last writer's close, and a write for room or the
  last reader's close (EPIPE, and SIGPIPE to the writer);
- a signal ends either wait, and a write of `PIPE_BUF` (512) or less is never
  split.

A U-mode app's pipe I/O goes through a kernel buffer, so no user page is held
while it waits.

## Entering and leaving the kernel

`tools/patch-umode.py` patches IDF's `vectors.S` and the IPC interrupt's
handler. Every way in from U goes through one entry and every way back through
one exit.

**No exception is handled where it was taken.** This core locks up when an
exception arrives while an earlier one is unretired, even another task's: the
second traps inside the first's handler, the core stops with interrupts dead,
and the watchdog resets the chip. So the vector sends an exception from U to
`espix_um_trap`, which `mret`s at once into `espix_um_kentry()`, with the
user's registers where the vector saved them and the stack below them. There
the syscall, page fault or fault runs as ordinary task code: it can block,
sleep, take the FPU through IDF's lazy trap, or end the process.
`espix_um_resume()` then `mret`s back to U. After a watchdog reset
the boot log shows each core's last two traps, from the debug-assist lockup
monitor.

- **The entry swaps `mscratch` with `t0`**, never with `sp`: IDF's hardware stack
  guard checks every write to `sp`. `mscratch` holds the thread's kernel stack top
  while it runs in U, and 0 in M.
- **On entry from U**, `satp` is set to bare and `gp`/`tp` are reloaded for the
  kernel; the IPC interrupt saves the app's `satp` and puts it back.
- **Interrupt frames are 160 bytes and carry the task's privilege.** Interrupts
  reach U-mode regardless of `mintthresh`, so FreeRTOS preempts an app with no
  extra work, and the exit returns to whichever privilege the frame says.
- **Every exit writes an `mcause`** whose MPP, MPIE and level agree with where it
  returns: the CLIC keeps them there, and `mret` uses them.
- **IDF's lazy FPU trap takes FLW and FSW** as a task's first FPU instruction on
  this S31 (`umode flw`), although its EXT_ILL workaround is built for the P4
  only. It serves kernel code; U-mode never reaches it.
- **A thread's FP state is its own** (`fpu[33]` in its thread), as on Linux. An
  entry from U with FS dirty saves it: a trap in `espix_um_kentry()`, an
  interrupt in the vector before `rtos_int_enter`. The exit to U loads the
  thread's `satp`, flushes a stale ASID, and loads its FP state with FS clean,
  after saving the registers of any kernel task IDF holds in the FPU lazily. A
  thread that never ran FP code returns with FS off, and its first FP
  instruction traps to espix, ahead of IDF's coprocessor checks, for zeros.
  Signal frames, `fork` and `exec` carry, copy and clear it.

**Exceptions from U-mode** are routed before IDF's panic path:

| cause | goes to |
|---|---|
| `ecall` from U (8) | the syscall dispatcher |
| page fault (12, 13, 15) | map on touch, copy-on-write, stack growth, or SIGSEGV; a page the pool cannot fill is SIGKILL, reported as out of memory |
| access fault (1, 5, 7) | SIGSEGV or SIGBUS |
| illegal instruction (2) | an AMO the loader replaced, done here; else SIGILL |
| breakpoint, misaligned | SIGTRAP, SIGBUS |

An app's exit, its faults and its fatal signals end the process from task
context, as an M-mode app's `exit()` does.

A fault that no handler takes is reported with the trap's registers and the
library each of `pc` and `ra` is in, so the host can resolve them:

```
testsprite2: Segmentation fault (pc 0x6ff26abc, address 0x65beb000)
testsprite2: ra 0x6ffd6df8 sp 0x7ffff8d0 fp 0x0002bf60
testsprite2: pc in /lib/libc.so +0x4cabc
testsprite2: ra in /lib/libSDL2.so.2 +0x97df8
```

An app's pages come from the kernel's frame pool, shared with everything else,
and there is no per-app budget yet ([APP-MEMORY.md](APP-MEMORY.md)): an app
that allocates past the free PSRAM takes the board's memory, and its next touch
is the out-of-memory above rather than a `malloc()` returning NULL. The pool
does stop short of the last `CONFIG_ESPIX_UM_FRAME_RESERVE_KB` (256 KB by
default), so the desktop, the VNC server and the rest keep a cushion for what
they allocate after an app has grown; a frame it cannot take is logged with the
pool and heap state:

```
umode: frame_alloc(fill): no frame: chunks 42, free frames 0, psram 259/70 KiB, internal 88 KiB
```

`addr2line -e build-libc-<target>/split/libc.so 0x4cabc` (and the library's own
build directory for the `ra`) turns those into functions. An app built with
`-DCMAKE_BUILD_TYPE=Debug` keeps frame pointers (`-fno-omit-frame-pointer -g`),
so its own frames can be walked as well.

## Shared libraries

**An app names the libraries it needs, and the kernel links them at `exec`**
(`umode_dl.c`), as Linux's `ld.so` does from user space. The files are standard
ELF: an app is linked against `libc.so` (`DT_NEEDED`, a PLT and GOT, `-z now`)
and stays an executable at `0x10000`.

- **Found by name**, in `/lib` and then `/usr/lib`, breadth first, each once.
- **Loaded once.** A library's file is read when the first app needs it, and
  its pages are kept while any process maps it and 30 seconds after the last. A
  file replaced since gives the next app the new one; the old one goes with its
  last user.
- **One base for every process**, chosen at first load in the libraries' window,
  so its text is the same frames everywhere. Its data is a template each process
  copies a page of when it first writes it; its bss is zero pages as touched.
- **Bound by name**, every reference at once: the executable first, then each
  library in load order, so an app's own `malloc` replaces libc's, as on Linux.
  The relocations are RISC-V's `RELATIVE`, `32`, `JUMP_SLOT`, `COPY` and the TLS
  ones; text relocations are refused, and their AMOs are done in the kernel as
  an app's are.
- **One static TLS block**: the executable's at `tp`, then each library's.
- **A failure names what is missing**: `/lib/libq.so: not found`, or
  `symbol getpgrq not found (needed by /bin/app)`, and the process does not start.

`/lib/liblvgl.so.9` is the other library espix builds (`tools/build-lvgl-so.sh`),
for LVGL apps that share one copy ([apps/README.md](../apps/README.md#lvgl-apps)).

**A process starts as on Linux**: `sp` at argc, then argv, envp and the auxv
(`AT_PHDR`, `AT_ENTRY`, `AT_PAGESZ`, `AT_RANDOM`, `AT_HWCAP`, `AT_EXECFN` and
the rest). espix adds `ESPIX_AT_DL`: the objects loaded, with their program
headers, bases and TLS offsets (`struct espix_dl`, `espix_syscall.h`).
`libc.so`'s start (`libespix/start.c`) sets up TLS from it, runs each library's
constructors and then the executable's, and at exit their destructors;
`getauxval()` and `dl_iterate_phdr()` read it. A `-static` app gets the same
start and the one object.

**A position-independent executable** (`-fPIE -pie`, an `ET_DYN` marked
`DF_1_PIE`) is relocated as a library is, to `0x10000`. A plain shared object is
an M-mode app.

**The linker is the kernel's, and not `elf_loader`.** `elf_loader` relocates one
private copy of an object into the kernel's heap: right without an MMU, but it
has no address spaces, cannot share text or copy on write, and has no
`DT_NEEDED` or TLS. A loader in user space (`PT_INTERP`) would need file
mappings that share clean pages between processes, and picolibc has none.

## The app side

**A U-mode app has a libc of its own**, as on Linux: `/lib/libc.so`, all of
espix's build of picolibc (`tools/build-libc.sh`) with `libespix`
(`user/libespix/`), espix's OS layer, inside it, as musl's `libc.so` holds its
own syscalls. Each process has its own copy of its data:

- `crt0` and `crt1`, in the app: the entry, which hands `main` to `libc.so`;
- the calls picolibc's POSIX layer makes (`read`, `write`, `open`, `sbrk`...) as
  `ecall` wrappers;
- stdin, stdout and stderr on fds 0-2, and thread-local storage through `tp`,
  `errno` in it;
- POSIX threads, on the kernel's threads and futexes;
- signals: `sigaction`, masks, `alarm` and `setitimer`, and the restorer a
  handler returns through;
- sockets, `poll` and `select` (over `poll`), name lookup, `getifaddrs`, the
  user and group database, `getrandom`, and `syslog` into the kernel log;
- processes: `fork` (with `pthread_atfork` and libc's lock held across it),
  `vfork`, the `exec` family with a `PATH` search, `wait`, pipes, sessions and
  groups, `umask`, `posix_spawn`, `system`, `popen` and `daemon`; the last four
  are weak, for an app that brings its own;
- headers picolibc lacks (`sys/socket.h`, `netinet/in.h`, `netdb.h`,
  `semaphore.h`, `gettid()`, `popen()`), and in `user/include/common` the ones
  M-mode apps get from espix too (`syslog.h`, `ifaddrs.h`, `dlfcn.h`, `poll.h`).

`espix-cc` defines `ESPIX_POSIX_APP`, and `ESPIX_UMODE_APP` or `ESPIX_NOMMU_APP`
for source that must tell the two chips apart.

`tools/espix-cc` compiles and links an app, as `musl-gcc` does for musl, with the
kernel's 64-bit `off_t`, no `cm.popret` (as IDF builds the kernel; with it
libespix's mutex deadlocked, [GOTCHAS](GOTCHAS.md)), and the barriers and
spinlocks picolibc's headers leave out (their feature macros follow what IDF's
own pthread implements). `-static` links `libespix` and all of libc into the app
instead of naming `libc.so`.
`cmake/espix-uapp.cmake` is the CMake toolchain file over it: every
app under `apps/` is a plain CMake project built that way by `tools/build-apps.sh`
and staged as `<name>`, for either chip (`-DESPIX_TARGET=esp32s3`). The test app
is built the same way.

App source is unchanged; it includes only standard headers. The kernel's libc
cannot be shared: its state (stdio, `errno`, `strtok`, time results) is kernel
memory. `hello`'s code segment is 1 KB, 12 KB with `-static`.

**Built without PIE and the hardware loop** (`xespv`, `xesploop`). Only core 1
has them, and IDF pins a task that uses one to core 1 for good. Without them a
U-mode app and its threads run on either core.

**The loader chooses by ELF type**: an executable, or a position-independent one,
is a U-mode app; a shared object is an M-mode one. hello, plasma, Doom and mosquitto are POSIX apps on both chips.
neopixel, an IDF project whose RMT callbacks run in an interrupt, is the one
app that is not a POSIX app, and runs on the S3 only. The plan is for it to
move to an Arduino layer on POSIX ([ROADMAP.md](ROADMAP.md)).

**Built-in programs.** espix's own commands and daemons are processes too, and
can become U-mode processes later: linked into the kernel image as a section of
their own, built against the U-mode runtime, mapped into each instance (text
shared, data copy-on-write), and reaching the kernel only by syscalls. The
mapping works wherever the kernel's text lives.

## Syscalls

**A number in `a7`, arguments in `a0`-`a5`, the result in `a0`**, negative errno
on failure, like Linux. A call Linux has with the same arguments and meaning
takes Linux's rv32 number (`read` 63, `mmap2` 222, `futex_time64` 422); the rest
are espix's own, from 2048: calls rv32 Linux has only under other arguments
(`open`, `stat`, the signal calls) and espix's own (the screen, sound). The
structs are espix's and fixed-width; flag and errno values are picolibc's, which
both sides use. Socket options, flags and sockaddrs are lwIP's and poll's values
IDF's: the kernel passes them to lwIP unchanged, `user/include` mirrors them, and
`umode_net.c` asserts each at build time. The list is `include/espix_syscall.h`,
two X-macros (Linux's numbers, espix's own) that the kernel's dispatch and
`libespix`'s numbers are generated from; `tools/syscalls.py` checks each Linux
number on every build and keeps the table in [POSIX.md](POSIX.md#syscalls) and
`<sys/syscall.h>`'s `SYS_` names, which `syscall()` takes.
An app's `.note.espix` carries the ABI version it was built for, and `exec`
refuses another, so an app built before a renumbering is told to be rebuilt
rather than making the wrong calls.

**Each process has its own descriptor table**, as on Linux: small numbers from 0,
the lowest free one for each open, 0-2 the process's streams, and behind each a
kernel descriptor, directory or socket. An app can name only its own, and `dup2`
onto 0-2 redirects them; a socket's descriptors share it, and its `O_NONBLOCK`.
The table is closed before the kernel's owned-descriptor sweep, while its
numbers are still the process's.

**A blocking call waits where a signal can end it.** lwIP's socket is always
non-blocking; a call the app made blocking waits in `esp_vfs_select()` beside the
process's wake eventfd, the same wait an M-mode app's `select` and `poll` use. A
signal writes the eventfd, and then a handler that is due ends the call with
EINTR (restarted under `SA_RESTART`, except `poll`, as on Linux), a stop parks
the thread inside the wait, and a signal whose action is nothing leaves it
waiting. `SO_RCVTIMEO` and `SO_SNDTIMEO` are the kernel's to keep. A regular
file in `poll` is always ready. stdin on a terminal is its tty: `read` and `poll`
both go to it, so a key's bytes that arrive together are each there for the next
read, as `poll` says, and VMIN, VTIME and canonical lines are the tty's.

**The syscall table is part of espix's ABI.** An M-mode app calls kernel functions
through the symbol tables (`abi_*.c`); a U-mode app reaches the same functions by
syscall, with its pointers copied in front. libc itself is inside a U-mode app, so
the table holds only kernel work:

- files and directories;
- sockets, select and poll;
- processes, signals and identity;
- time and sleep;
- memory (`brk`, `mmap`);
- a futex-like wait and wake for pthread mutexes;
- gfx, audio and the drivers espix keeps.

A result the kernel would point into its own memory for (getpw*, name lookup) is
copied into a buffer the app passes.

**The screen and audio are `espix_gfx.h` and `espix_audio.h` in both builds.** An
M-mode app calls the kernel's functions; a U-mode app's `libespix` makes them
syscalls on handles its process holds, eight at most, each the screen, a
window, a surface or a stream. A call using a handle holds a reference, so a
handle one thread frees goes when another's call on it returns, and what a
process ends or execs holding is freed or closed then, however it ends.

- **A surface's pixels are lent to the app.** The kernel allocates them
  page-aligned in PSRAM, zeroed, and maps them whole below `0x70000000`, with
  their PTEs marked lent (a software bit) so the table never frees them. The app
  draws where the PPA reads, and a present is one syscall. Freed, the surface is
  unmapped at once and released once no kernel call holds a pointer into it, as
  an unmapped frame is.
- **The screen's own lock** (`espix_gfx_lock`) is a surface the screen's size,
  copied to the canvas on present.
- **An audio write waits while the ring is full**, 50 ms at a time with a look
  for a signal between, so a kill ends it at once; after a second with no room it
  returns 0, as an M-mode write does. A stream belongs to the process, not to the
  task that opened it.
- **Doom's timedemo** (demo1, 5026 tics, both builds at `-Og`) runs at 39-41 fps
  in U-mode and 43.5 in M-mode.

**The dispatcher runs in the calling thread's task, on its kernel stack, with
interrupts on.** A syscall that blocks is an ordinary FreeRTOS block.

**User pointers go through a software page walk**, a page at a time, mapping an
untouched page on the way. The kernel never uses `MPRV`: an `MPRV` access to an
invalid PTE stops the hart without a trap.

## Threads and stacks

**A thread is a FreeRTOS task with two stacks**: its task stack is the *kernel*
stack, used only in syscalls and interrupts, and its *user* stack is in the
app's address space. Across the test suite the kernel stack's high-water is
3.8 KB, exec and file I/O included; a U-mode app's task gets 8 KB
(`CONFIG_ESPIX_UM_KSTACK`), chosen at spawn from the ELF's header, whatever its
name. Its own stack and heap are sized by what it touches.

**Thread creation** (`THREAD_CREATE`) makes the task as a thread of the
process, gives it a stack span, and enters U at the start routine with the TLS
block the app passes in `tp`, as Linux's `clone` with `CLONE_SETTLS` does. The
thread writes its tid into a word the app names before running, and the kernel
zeroes that word and wakes it when the thread ends (`CLONE_CHILD_CLEARTID`);
`pthread_join` waits on it. A thread's task is unpinned and its FP state lives in
the thread, so threads spread over both cores; `sched_getcpu()` (`GETCPU`) says
which.

**`exit()` from any thread ends the process**, with that status. Every thread is
stopped as a kill stops it, and the main thread tears the process down once the
others have left. The main thread's `pthread_exit` leaves the process to its
threads, and it ends with 0 when the last one does, as on Linux.

**User stacks grow** into an 8 MB reservation (Linux's `ulimit -s`), with an
unmapped guard page below; a fault in the guard is SIGSEGV. No app needs a stack
size chosen for it.

**Futexes** (`FUTEX`, wait and wake) are private to the process: its own list of
waiters, under its lock. A waker notifies the waiting task while holding that
lock, so the waiter cannot leave, and its task cannot end, before the notify
lands. `libespix` builds mutexes, condition variables, rwlocks, barriers,
spinlocks, semaphores, once and keys on them, and the locks picolibc's `malloc`
and stdio take. Its read-modify-writes are LR/SC, never AMOs.

**The kernel does an app's AMOs.** A U-mode AMO on this S31 can lose an update
against an AMO on the same word from the other core ([GOTCHAS](GOTCHAS.md));
LR/SC and M-mode never do. So the loader replaces each AMO in the image's code
sections with `unimp` and keeps a table of their addresses and instructions;
the illegal-instruction exception looks `mepc` up there, does the operation on
the user's word as LR/SC, puts the old value in `rd` and resumes. One costs
about 1,150 cycles, a null syscall's worth. `uapp amo` checks it from both
cores; with `CONFIG_ESPIX_UM_AMO_TRAP` off it measures the hardware instead.

**The tables are shared, so changes to them are locked and flushed everywhere.**
A page fault on a page another thread just mapped is resumed, not a SIGSEGV.
An unmap (a shrinking heap, an ended thread's stack) marks the ASID stale on the
other core, and if that core runs it now, flushes it there by a cross-core
interrupt before the frames are freed. A frame a syscall is reading or writing
into is pinned, and an unmap meanwhile frees it when the syscall lets go.
Pinning a page that is mapped already takes no lock: the pinner counts itself
before it reads the PTE, and an unmap clears the PTE before it reads the count,
so one of them sees the other.

## Signals, stopping and faults

A thread in U-mode holds no kernel lock, so a signal may reach it at any
instruction. Every return to U checks for one: a signal pending that the thread
does not block, a stop or a kill. If there is one, the return goes to a pc that
is never mapped instead (`espix_um_return_to()`). The fault that follows hands
the work to `espix_um_sig_deliver()` as the thread's own task code, where it may
block and touch user memory; nothing of it runs inside an interrupt.

| the target is | it takes the signal |
|---|---|
| running in U on this core | at the next interrupt's exit |
| running in U on the other core | at once, by a cross-core yield: 42 µs from `kill` to the handler (`uapp sigasync`) |
| inside a syscall | on the way back to U; a blocking call a caught signal ends returns `EINTR`, or restarts under `SA_RESTART` |

**A handler** gets a frame pushed onto the stack it was running on
(`struct espix_sigframe`): the `siginfo_t`, the mask to go back to, pc and
x1-x31, and f0-f31 with `fcsr`. It is entered with the signal in `a0`, the
`siginfo_t` in `a1`, the frame in `a2` and `ra` at libespix's restorer, whose
`SIGRETURN` puts everything back. `SA_SIGINFO`, `SA_RESTART`, `SA_RESETHAND` and
`SA_NODEFER` work; reads and writes restart, sleeps and futex waits return
`EINTR`, as on Linux.

**Actions are the process's, masks each thread's.** A process's signal goes to
one thread that does not block it: the first back to U, or the first blocking
call to claim it, so only that call ends early. `raise()` and a fault go to the
calling thread.

**A fault is a signal.** It goes to the thread's handler with `si_addr` set; if
the signal is blocked or not caught, the process ends with 128 + the signal, and
the board keeps running.

**SIGSTOP** parks each thread as it next returns to U or wakes in a blocking
call, holding nothing; SIGCONT lets them go, and SIGKILL wakes a stopped process
to end it. SIGTSTP, SIGTTIN and SIGTTOU stop it the same way unless caught, so
Ctrl-Z stops a computing app at once and the shell makes it a job for `fg` and
`bg`. **A fatal signal** ends the process from the thread that takes it,
as `exit()` does; SIGKILL gives 137, as on Linux.

## Beside an S31 Linux port

[annoyedmilk/esp32-s31-linux](https://github.com/annoyedmilk/esp32-s31-linux)
runs Linux in S-mode on core 1, OpenSBI in M-mode, and IDF on core 0. Where the
two meet the same silicon:

| | that port | espix |
|---|---|---|
| leaving a trap | `handle_exception` `sret`s to itself before its handlers: only `sret` lowers the CLIC level | the trap `mret`s into `espix_um_kentry()` before any work: an exception taken inside an unretired one locks the core |
| interrupt level on return | `sret` restores it only from an interrupt-type `scause` | every exit writes an `mcause` with the level |
| a null syscall | `getpid` 1.1-1.2 µs, trap code (4.6 KiB) run from SRAM | `getppid` 2.9 µs, trap path in SRAM |
| FPU | off, soft-float: Linux needs D, which the chip lacks | F for U-mode apps (ilp32f), each thread's state saved on entry and loaded on exit |
| new code | `fence.i` leaves stale lines; OpenSBI writes back D and invalidates I | `esp_cache_msync`, D written back then I invalidated, per executable page |
| isolation | Sv32 for processes, PMP keeps IDF's core out of Linux memory | Sv32 per process, `cpu_apm` open to U, no PMP (IDF locks it) |

## The S3: POSIX apps without an MMU

A POSIX app is one source and one interface on both chips: `espix-cc` builds it,
`libespix` is its OS layer, and its syscalls are the same numbers and structs.
The S3 has no MMU, so there it runs as Linux runs a program without one:

| part | S3 | S31 |
|---|---|---|
| build | `espix-cc --target=esp32s3`: a shared object the loader relocates | `espix-cc`: a static executable |
| a syscall | a direct call to `espix_syscall()` | `ecall` |
| descriptors, files, sockets, `poll`, pipes, `wait`, sessions, `umask` | the process's own table, the same code (`umode_sys.c`, `umode_net.c`) | the same |
| user pointers | range-checked and used as they are (`posix_uaccess.c`) | walked through the table |
| libc | its state in the app, its code in `/lib/libc.so`, bound by name at load | all of it in `/lib/libc.so`, bound by name at `exec`, its data each process's own |
| `malloc`, threads, signals, the screen and audio | the kernel's, per process | `malloc` in the app; threads, signals and surfaces by syscall |
| `mmap` | a block of the process's own memory, the size asked; no `MAP_FIXED` | pages, mapped on touch |
| `fork` | ENOSYS, as on a Linux without an MMU | copy-on-write |
| `vfork` | the child runs on the parent's task until it execs or exits | the child borrows the address space |
| `exec` | the new program loads on the process's own task, in place | the same, in a fresh address space |

**An app's libc state is its own, and its code is shared, on both chips.** On the
S31 that is a library's own data ([Shared libraries](#shared-libraries)). Without
an MMU a library can have per-process data only with the compiler's help (Linux
uses FDPIC, which Espressif's Xtensa GCC does not offer), so the S3's picolibc is
split (`tools/libc-split.py`). What owns data or allocates (stdio's streams,
`getopt`, `TZ` and `localtime`, `atexit`, `environ`, `fopen`) links into each app,
so two apps never share it. Pure code (the `printf` and `scanf` engines, strings,
math, `qsort`) is one `/lib/libc.so`, loaded when the first app starts and kept
30 seconds after the last. An app's `.note.espix` names the `libc.so` build it was
linked against, and another build is refused at `exec`. An app's own libc and
libespix are linked hidden, so its names bind inside it; what it leaves undefined
resolves to `libc.so` first, then the kernel's tables. `errno` is a call the
kernel answers per thread; the allocator is the kernel's per-process arena;
libc's locks, its libc-wide one included, are mutexes of the process, freed with
it. `hello` is 4.4 KB.

The S3 loads the other libraries an app names (`DT_NEEDED`) the same way: each
from `/lib`, once, kept 30 seconds after its last app, its names bound before
`libc.so`'s. One with state keeps it per process through
`espix_proc_libdata(key, size)`, a zeroed block in the process's arena: LVGL's
`lv_global_t` is one (`user/lvgl/lv_global_espix.c`).

`espix-cc -static` links all of libc into an app on either chip, and it needs no
`libc.so`. `stdin`, `stdout` and `stderr` are streams over descriptors 0-2.

`libc.so` is 187 KB of code on the S3 and 391 KB on the S31, which holds all of
libc and libespix, paid once while any app runs. An S31 app carries a PLT entry,
a symbol and a relocation for each libc function it calls. Its read-only
segment (code, constants, and those), in bytes:

| app | `-static` | with `libc.so` |
|---|---|---|
| hello | 12,000 | 986 |
| plasma | 13,248 | 1,957 |
| doom | 263,704 | 246,896 |
| mosquitto | 217,816 | 187,116 |
| testapp | 62,248 | 34,728 |

**A mapping is a block of the process's memory**, as on Linux without an MMU:
exactly the length asked, aligned as `malloc`'s, and given back whole by
`munmap` (a part is EINVAL). A file's bytes are read in when it is mapped; a
shared writable mapping is written back by `msync`, `munmap` and exit, and is not
coherent with `read`, `write` or another mapping of the file between those.
`mprotect` changes nothing it could enforce, `MADV_DONTNEED` zeroes a private
anonymous range, and `mincore` reports every page resident.

**`exec` and `vfork` keep a process what it is on Linux.** `exec` ends the
process's other threads, keeps its pid, parent, descriptors not marked
close-on-exec and ignored signals, gives back its arena, mappings and image, and
loads the new program on the same task. `environ` is the app's own, so what
`setenv` changed is what `execv` passes on. `vfork()` is a macro in `unistd.h`: a
`setjmp` in the caller's frame, then a syscall that makes the child a process of
its own (pid, descriptors, signal actions) running on the parent's task and
memory. The child's `exec` starts its program on a task of its own, its `_exit`
ends it, and either way the parent resumes at the `setjmp` with the child's pid.
`posix_spawn`, `system` and `popen` are `libespix`'s, over `vfork` and `exec`.

**Threads and signals are an M-mode app's**: IDF's pthreads behind the ABI, and
handlers run when the app calls in, which every syscall's return is. A syscall
runs on the calling thread's own stack, where Linux has a kernel stack beside
it, so a thread gets 16 KB in PSRAM unless the app asks for a size, and a size
it asks for gets 8 KB more. A kill the app does not answer ends it at its next
syscall, as SIGKILL would, rather than by deleting its task.

**The main stack is one block, sized when the app is linked**, as Linux without
an MMU sizes it: FDPIC's loader reads `PT_GNU_STACK`'s size, and so does
espix's. `-Wl,-z,stack-size=N` asks for N bytes; an app that asks for less, or
nothing, gets 16 KB in PSRAM. Every syscall runs on it too, so N covers the
kernel's frames as well as the app's: htop asks for 32 KB (it reaches 22) and
Doom for 256 KB. Nothing guards its end. An overrun damages the heap block below
it, which the `heapdebug` profile reports with the block's owner and bytes
(`crash heap` shows one), and a process that exits having used all but 512
bytes of its stack is named in `dmesg`.

The S3 does not get isolation, asynchronous signals, growing stacks or
copy-on-write; tests that need them skip there. An app's fault ends only the app
on both (`37-faults`).

mosquitto, plasma and Doom build for the S3 from the same projects as for the S31
(`mosquitto` is 230 KB). `mosquitto
-d` fails on the S3 with "Error in fork: Function not implemented", as it would on
a Linux without an MMU.
An app built by IDF (`project_elf`, neopixel) links the same libc through
`cmake/espix-app.cmake`, on the S3 only. IDF's socket headers inline `socket()`
and the rest to lwIP's names, which libespix answers with the process's own
sockets.

## Milestones

Each leaves `make test` green on both targets.

| | what | done when |
|---|---|---|
| M1 | vectors patch, address spaces, the loader, `write` and `exit`, the app runtime | done: `tests/suites/32-umode.sh` |
| M2 | files, time, identity; `brk` and pages mapped on touch; testapp relinked; the kernel stack measured | done: `32-umode` |
| M3 | threads, futex wait and wake, TLS; shared tables flushed on both cores | done: `32-umode`, and the thread checks of `30-proc` pass in U-mode |
| M4 | asynchronous signals, SIGSTOP and Ctrl-Z anywhere, faults to handlers | done: `32-umode`, and `35-signals` in U-mode |
| M5 | gfx surfaces mapped into the app; audio writes | done: `64-gfx` |
| M6 | sockets, select, poll | done: `32-umode`, and `60-net`'s test app serves TCP |
| M7 | growable stacks; `mmap`; shared text between instances | done: `32-umode`; Doom grows its stack and maps its zone |
| M8 | `fork()` on copy-on-write, `vfork()`, `exec()` in place, `wait`, pipes, sessions | done: `32-umode` |

Open:
- **A null syscall costs 920 cycles (2.9 µs)** round trip (`uapp bench`), about
  330 instructions, nearly all cache hits. A load or store takes 3 cycles and a
  CSR write 5 to 6 (`umode cost`), so the 31 registers saved and restored are
  190 of them. The cache controller counts I-cache hits, misses and fills per
  core (`0x2C000180` on), which tells whether moving code would help before it
  is moved: the I-cache is 2-way, and three hot lines in one set miss every
  time.
- **Why a U-mode AMO is not atomic across cores, and why `cm.popret` broke the
  mutex**, are not known; both look like rev v0.0 silicon. The AMO needs U-mode
  execution: data translated at U privilege (`MPRV`) is clean, which leaves
  translated instruction fetch or the core's mode ([GOTCHAS](GOTCHAS.md)). A
  lead: S-mode code with `TEE_SUPERVISOR_PRIV_SEL` set and clear, to tell the
  bus's REE path from the core. Espressif's own U-mode world, ESP-TEE, runs on
  single-core chips only. For Espressif: both, with `uapp amo` as the
  reproducer, and whether the S31 shares the popret issue IDF flags on the C5,
  C61, H4 and P4 (`SOC_CPU_ZCMP_POPRET_ISSUE`). Recheck both on IDF f011425,
  which raises the S31's core voltage (dbias 26 to 28) and turns PVT off by
  default: they were measured before it.
- **An app's atomics cost a trap each** while the kernel does them. A toolchain
  with GCC's Zalrsc-only exchange fix ([UPSTREAM](UPSTREAM.md)) lets `espix-cc`
  build without Zaamo, and picolibc and libstdc++ rebuilt the same way, so that
  apps carry no AMOs and pay nothing.
- **Deleting a task preempted in U-mode leaks about 1 KB of internal RAM.** A kill
  only comes to that when an app stays over 250 ms inside a syscall that cannot
  be interrupted; otherwise the app leaves on its own. A thread deleted that way
  also leaves its `espix_um_thread_t`; a TLS deletion callback on
  `ESPIX_TLS_UM_IDX` (IDF calls it as the task is freed) would free both.
- **Futexes are private to a process**, so a mutex in memory shared across
  `fork()` cannot be waited on from both sides: a shared futex keyed by the
  frame would make process-shared mutexes, condition variables and semaphores
  work.
- **Signals are a set per process, not a queue**: two of one kind before
  delivery are one, and there are no real-time signals, `sigqueue`, `sigwait`
  or `sigaltstack` yet, nor `pthread_kill` to another thread.

## Decisions

- M and U only; no S-mode.
- One fixed link address for apps (a PIE is moved to it); a table per process;
  ASIDs from an allocator.
- Refcounted 4 KiB frames; pages mapped on touch; copy-on-write.
- Page tables in PSRAM; user pointers through a software walk, never `MPRV`.
- `cpu_apm` region 0 open to REE; the MMU isolates.
- espix's own loader, not `elf_loader`: an address space maps pages, shares text
  and copies on write, where `elf_loader` relocates one private copy.
- Shared libraries are standard ELF, linked by the kernel at `exec`, each at one
  base in every process.
- U-mode apps link `libc.so`, picolibc with `libespix` inside; M-mode apps stay,
  chosen by ELF type.
- Syscall numbers and structs are espix's own.

## Open questions

- **Drivers from U-mode apps:** RMT and GPIO are MMIO and interrupt callbacks,
  M-mode-app features until a driver gets a syscall face.
