# User-mode apps on the S31

On the ESP32-S31 a POSIX app runs in RISC-V user mode, in an address space of
its own. The S3 has no MMU and runs the same apps as Linux runs a program
without one ([the S3](#the-s3-posix-apps-without-an-mmu)).

## Contents

- [Design](#design): [why](#why), [what it costs](#what-it-costs),
  [decisions](#decisions)
- [Memory](#memory): [address spaces](#address-spaces),
  [copy-on-write and shared text](#copy-on-write-and-shared-text),
  [mappings](#mappings)
- [Processes and threads](#processes-and-threads):
  [fork, vfork, exec, wait](#processes-fork-vfork-exec-wait),
  [threads and stacks](#threads-and-stacks),
  [signals](#signals-stopping-and-faults)
- [The kernel boundary](#the-kernel-boundary):
  [entering and leaving](#entering-and-leaving-the-kernel),
  [faults](#faults), [syscalls](#syscalls), [the screen and audio](#the-screen-and-audio)
- [Libraries and the app side](#libraries-and-the-app-side):
  [shared libraries](#shared-libraries), [the app side](#the-app-side)
- [What the S31 demands](#what-the-s31-demands):
  [unknowns](#unknowns), [beside an S31 Linux port](#beside-an-s31-linux-port)
- [The S3: POSIX apps without an MMU](#the-s3-posix-apps-without-an-mmu)

## Design

### Why

An M-mode app shares the kernel's privilege and address space
([ARCHITECTURE.md](ARCHITECTURE.md#one-address-space-unless-the-chip-has-an-mmu)),
so a wild write corrupts the kernel, a fault in a kernel call can leave a lock
held, a signal handler runs only when the app calls in, `fork()` is impossible,
and stacks are fixed. The S31 makes the boundary cheap: 37 cycles from `mret`
into U-mode to the trap back, 32 for a page fault, 11 for a TLB miss, and ASIDs
that work.

FreeRTOS, ESP-IDF, the drivers and espix run in M-mode; apps run in U-mode.
S-mode is not used: it would need a translated kernel and a call boundary between
espix and IDF around every driver, to buy only what a software page walk gives.

### What it costs

- **A null syscall is 920 cycles (2.9 µs)** round trip (`uapp bench`), about
  330 instructions, nearly all cache hits. A load or store takes 3 cycles and a
  CSR write 5 to 6 (`umode cost`), so saving and restoring 31 registers is 190 of
  them. The cache controller counts I-cache hits, misses and fills per core
  (`0x2C000180` on): check them before moving code, since the I-cache is 2-way
  and three hot lines in one set miss every time.
- **An atomic add is about 40 cycles**, as LR/SC, which `espix-cc` compiles atomics
  to; an AMO instruction costs a trap, about 1,150 ([below](#what-the-s31-demands)).
  An uncontended mutex is about 140, locked and unlocked.
- **Doom's timedemo** (demo1, 5026 tics, `-Og`) runs 6 to 10% slower in U-mode than in
  M-mode.
- **`libc.so`** is paid once while any app runs
  ([sizes](#the-s3-posix-apps-without-an-mmu)).

### Decisions

- M and U only; no S-mode.
- One fixed link address for apps (a PIE is moved to it); a table per process;
  ASIDs from an allocator.
- Refcounted 4 KiB frames; pages mapped on touch; copy-on-write.
- Page tables in PSRAM; user pointers through a software walk, never `MPRV`.
- `cpu_apm` region 0 open to REE; the MMU isolates.
- espix's own loader, not `elf_loader`, which relocates one private copy into
  the kernel's heap: no address spaces, shared text, copy-on-write,
  `DT_NEEDED` or TLS. A user-space loader (`PT_INTERP`) would need file mappings
  that share clean pages, which picolibc lacks.
- Shared libraries are standard ELF, linked by the kernel at `exec`, each at one
  base in every process.
- Apps link `libc.so`, picolibc with `libespix` inside. M-mode apps stay, chosen
  by ELF type.
- Syscall numbers are Linux's where Linux has the call; the rest, and the
  structs, are espix's own.

## Memory

### Address spaces

**One Sv32 table per process.** A thread runs with its process's `satp`; espix's
own tasks run in M-mode, where `satp` does not apply. Every app is linked at the
same virtual addresses, as a static executable is on Linux:

| range | what |
|---|---|
| `0x00010000` up | the image: text, rodata, data, bss |
| above the image | the heap, grown by `brk` up to `0x20000000` |
| below `0x7B000000` | `mmap`, thread stacks among it, and kernel memory lent to the app (a gfx surface), growing down |
| `0x7B000000`-`0x7F000000` | shared libraries, each at one base in every process |
| below `0x80000000` | the main thread's stack, 8 MB |

- **Frames are 4 KiB of PSRAM, carved from 256 KiB chunks of the heap.** A 4 KiB
  block aligned to 4 KiB would cost two pages, the heap's header taking the page
  before it. A chunk is smaller when the heap has no room for a whole one, and
  goes back when its last frame does. Each frame counts the tables mapping it.
- **Pages are mapped when touched.** Every range is a region: the image's and its
  libraries' segments, bss, the heap, the stacks and each mapping. A page read
  before it is written is one shared zero frame; the first write, by the app or
  by a syscall copying into its buffer, gives it a frame of its own. A 4 MB
  `malloc` with 64 pages touched costs 256 KB. Shrinking the heap frees its
  frames. At exec only the pages that hold the file's bytes are loaded.
- **Resident pages**, the zero frame and lent memory aside, are a process's
  `HEAP` in `ps`; `/proc/meminfo`'s `UserMem` and `UserShared` count them over all
  apps.
- **Tables live in PSRAM.** The walker reads through the D-cache, so a PTE write
  needs no writeback. A typical app's table is 16 KiB.
- **ASIDs come from an allocator**, one per live process. A switch writes `satp`
  and keeps the TLB; a freed ASID is flushed on each core
  (`sfence.vma x0, asid`) before reuse.
- **A page that becomes executable** is written back from the D-cache and
  invalidated in the I-cache (`esp_cache_msync`).
- **`cpu_apm` region 0 is open to REE.** U-mode is REE, and the region covers
  flash and PSRAM; the page tables isolate. DMA goes through `hp_apm`, unchanged.
- **Apps always load into RAM.** A littlefs file is neither contiguous nor
  page-aligned, so it cannot execute in place. Running the *kernel* from flash
  is in [ROADMAP.md](ROADMAP.md#platform).

### Copy-on-write and shared text

**A page its region lets the app write but its PTE does not is copy-on-write.**
A write faults; the kernel copies the frame for the writer, or makes it writable
when the writer's table is the only one mapping it. The zero frame is always
copied, and a shared mapping's page never is.

**Two instances of one program share its text.** A read-only segment that shares
no page with another is kept while a process has it, found by its address, size
and CRC and checked byte for byte; the next instance maps the same frames. It has
a count of its own on each, so an instance that found it may map them after the
last one that had them mapped is gone. Data is each instance's own.

### Mappings

**`mmap` takes anonymous and file memory, private or shared**, with Linux's flags
and values (`user/include/sys/mman.h`), placed top-down below `0x7B000000` with a
guard page between mappings.

- **A file's page is one frame**, read in when first touched and mapped by every
  process that maps the file (`components/espix_fs/pages.c`). What one writes the
  others see at once, and `read()`, `write()` and `ftruncate()` keep to the same
  frames. The mapping has a descriptor of its own, so the app may close its own.
  Past the file's end a page is zero.
- **What a shared mapping changed is written back** when the page's last mapping
  goes, and by `msync()`, `fsync()` and `sync()`: each page is compared with the
  file, and only those that differ are written. A removed file's pages stay in
  memory until its last close, up to 256 KB of them, so a file used only to share
  memory costs the flash nothing.
- **A private page is the file's own frame until it is written**, then a copy.
- **`mprotect`** changes a range's permissions; `PROT_NONE` keeps the frame for
  when the range is opened again (a PTE software bit with V clear).
- **`MAP_FIXED`** replaces what is there and `MAP_FIXED_NOREPLACE` refuses to, in
  the mapping range only. **`MADV_DONTNEED`** drops the pages, refilled when next
  touched. `MAP_POPULATE` maps them at once, and `mincore` says which are.
- **The brk heap** is not the app's to unmap or protect.

**A `malloc` of 128 KiB or more is a mapping of its own**, as glibc's is: it costs
the pages touched, and `free` gives all of them back. `espix-cc` links
`libespix`'s allocator over picolibc's with `--wrap`, so libc's own allocations
take the same path. Doom's 6 MiB zone holds about 3.5 MB while it plays.

## Processes and threads

### Processes: fork, vfork, exec, wait

**`fork()` copies the table, not the memory.** Each page the parent maps is
mapped in the child too, read-only where it was writable, so whichever writes
first gets its own copy. Shared memory is filled first and mapped writable in
both; a shared file's pages are found by either when it touches them. The child
gets a copy of each descriptor (a file's shares its offset, a socket or pipe is
the same one), the signal actions and the calling thread's mask, one thread (the
caller's, returning 0 with the caller's registers and FP state), and the
parent's session streams. A surface, an audio stream, the screen and a directory
stream stay the parent's.

**`vfork()` lends the parent's address space.** The child runs on the parent's
table until it calls `exec` or ends; meanwhile the parent's calling thread waits
in the syscall and its other threads go on. The table is counted: a parent killed
meanwhile ends, and its child keeps the memory (`uapp vforkkill`). libespix's
`vfork` is a stub with no stack frame, since the child returns on the parent's
stack. `posix_spawn`, `system` and `popen` are built on it, as musl's are.

**`exec` replaces the image in place**: the same pid, task and descriptor table.
Every other thread ends first, as at an exit. Then the main thread jumps back to
its task's start, releases the old image (texts, table, AMO list, surfaces),
closes the close-on-exec descriptors, resets caught signals and loads the new
program. The mask, pending and ignored signals, the cwd and the credentials stay;
a set-id binary's owner becomes the credentials. Errors (`ENOENT`, `EACCES`,
`ENOEXEC`, `E2BIG`) come back before anything has changed. An M-mode ELF needs a
task of its own size, so an `exec` of one from U-mode fails with `ENOEXEC`.

**`waitpid()` sees the caller's children**, by pid, by group or any, with
`WNOHANG` and `WUNTRACED`, in Linux's status encoding. A child's end raises
SIGCHLD; under `SIG_IGN` or `SA_NOCLDWAIT` nobody waits for it. The finished list
keeps eight; a status a living parent has not taken is the last written over.
A process's children pass to init (pid 1) when it ends, and init reaps them.

**`setsid()` leaves the shell's session.** The process's streams become its
terminal's own, or `/dev/null`, and the session's hangup no longer reaches it:
that is how a `daemon()` outlives the `ssh` command that started it
(`32-umode`). `setpgid`, `getpgid` and `umask` work as on Linux; the umask is per
process, inherited, and applied by every create.

**A pipe is a kernel object for both kinds of app** (`pipe.c`): a 4 KB ring. A
read waits for data or the last writer's close, a write for room or the last
reader's close (EPIPE, and SIGPIPE). A signal ends either wait, and a write of
`PIPE_BUF` (512) or less is never split. A U-mode app's pipe I/O goes through a
kernel buffer, so no user page is held while it waits. A named pipe is the same ring,
found by the number of its file, as a Unix socket's is, and there while anybody has it
open. Kernel code that opens one is refused (`ENXIO`) unless it asked to wait
(`espix_fopen()`), so no server hangs on a user's.

### Threads and stacks

**A thread is a FreeRTOS task with two stacks**: its task stack is the *kernel*
stack, used only in syscalls and interrupts, and its *user* stack is in the
app's address space. The most the kernel stack has held is 5.2 KB;
a U-mode app's task gets 8 KB (`CONFIG_ESPIX_UM_KSTACK`), chosen at spawn from
the ELF's header.

**A thread is made by `clone`**, with the flags glibc and musl pass: it returns 0
from the call on the stack it is given, with its TLS in `tp`. Its tid is in the
word the app names before it runs, and the kernel zeroes that word and wakes it
when the thread ends (`CLONE_CHILD_CLEARTID`); `pthread_join` waits on it.
Threads are unpinned and spread over both cores; `sched_getcpu()` says which.
FreeRTOS runs them by priority, equals in turn, so their policy is `SCHED_RR`,
with priorities 1 to 10 and those above the process's own for root. A thread costs
430 bytes of internal RAM and 17 KB of PSRAM, and there can be 128 in the system
(`CONFIG_ESPIX_PTHREAD_MAX`; 32 on the S3), with an 8 MB stack each.

**A syscall may end on the other core.** With interrupts on, the kernel asks which
core it is on only at the moment it matters. IDF pins a task to its core for good
once it touches the FPU, and `setjmp()` does, so the kernel has its own without
those registers (`espix_setjmp()`).

**`exit()` from any thread ends the process.** Every thread is stopped as a kill
stops it, and the main thread tears the process down once the others have left.
The main thread's `pthread_exit` leaves the process to its threads, ending with 0
after the last, as on Linux.

**User stacks grow** into an 8 MB reservation (Linux's `ulimit -s`), with an
unmapped guard page below; a fault in the guard is SIGSEGV. A thread's is an
anonymous mapping `libespix` makes, unmapped when it is joined, or by the thread
itself as it ends when nobody will.

**Futexes** (`FUTEX`: wait, wake and requeue, `umode_futex.c`) know a word by
its address in its process, or, in memory a mapping shares, by the memory
itself, so one process wakes another's thread. A waker notifies while holding
the lock of the list, so the waiter cannot leave, nor its task end, before the
notify lands. `ESPIX_FUTEX_WAIT_OWNER` is espix's own: it also ends when the
thread whose id the word holds does, which is how a robust mutex passes on. Ids
fit in 20 bits for that: they go up to 1,048,574 and start again, leaving out
what is in use. A program on musl has Linux's `set_robust_list` instead.

**`libespix`'s locks are a word each** (`sync.c`): owner, count, kind and whether
somebody sleeps, changed only by compare-and-swap. That fits picolibc's 4-byte
types, which the toolchain's libstdc++ is built with, needs no memory of its own,
and works in whatever memory the lock is in. A condition variable is a count of
its wake-ups, and a wake-up nobody waits for makes no syscall. Joins, keys and the
locks picolibc's `malloc` and stdio take are in `pthread.c`. Every
read-modify-write is LR/SC, never an AMO.

**The tables are shared, so changes are locked and flushed everywhere.** A page
fault on a page another thread just mapped is resumed. An unmap marks the ASID
stale on every core, which then flushes before it next runs the process, and one
that runs it now is flushed by a cross-core interrupt before the frames are freed. A frame a syscall is reading or
writing is pinned, and an unmap meanwhile frees it when the syscall lets go.
Pinning a mapped page takes no lock: the pinner counts itself before it reads the
PTE, and an unmap clears the PTE before it reads the count.

### Signals, stopping and faults

A thread in U-mode holds no kernel lock, so a signal may reach it at any
instruction. Every return to U checks for a pending unblocked signal, a stop or a
kill; if there is one, the return goes to a pc that is never mapped
(`espix_um_return_to()`), and the fault that follows runs
`espix_um_sig_deliver()` as the thread's own task code. Nothing of it runs inside
an interrupt.

| the target is | it takes the signal |
|---|---|
| running in U on this core | at the next interrupt's exit |
| running in U on the other core | at once, by a cross-core yield: 42 µs from `kill` to the handler (`uapp sigasync`) |
| inside a syscall | on the way back to U; a blocking call a caught signal ends returns `EINTR`, or restarts under `SA_RESTART` |

- **A handler** gets Linux's `struct rt_sigframe` pushed onto the stack it was
  running on: the `siginfo_t`, then a `ucontext_t` with the mask to go back to,
  pc, x1-x31, f0-f31 and `fcsr`. It is entered with the signal in `a0`, the
  `siginfo_t` in `a1`, the `ucontext_t` in `a2`, and in `ra` a pc that is never
  mapped, whose fault puts everything back: Linux returns to its vDSO there.
  `SA_SIGINFO`, `SA_RESTART`, `SA_RESETHAND`, `SA_NODEFER` and `SA_ONSTACK`
  (`sigaltstack()`) work, for signals 1 to 64; reads and writes restart, sleeps
  and futex waits return `EINTR`.
- **Who sent it** is kept from the sending on, with `sigqueue()`'s value or a child's
  status: a note for each pending signal, one a kind below 32 and a queue above
  (`espix_sig_post_locked()`).
- **Actions are the process's, masks each thread's.** A process's signal goes to
  one thread that does not block it: the first back to U, or the first blocking
  call to claim it. `raise()` and a fault go to the calling thread, and
  `pthread_kill()` to the one it names.
- **A fault is a signal**, with `si_addr` set. Blocked or not caught, it ends the
  process with 128 + the signal, and the board keeps running.
- **SIGSTOP** parks each thread as it next returns to U or wakes in a blocking
  call, holding nothing; SIGCONT lets them go, and SIGKILL wakes a stopped process
  to end it. SIGTSTP, SIGTTIN and SIGTTOU stop it the same way unless caught, so
  Ctrl-Z stops a computing app at once.
- **A fatal signal** ends the process from the thread that takes it; SIGKILL
  gives 137.

## The kernel boundary

### Entering and leaving the kernel

`tools/patch-umode.py` patches IDF's `vectors.S` and the IPC interrupt's
handler. Every way in from U goes through one entry and every way back through
one exit.

**No exception is handled where it was taken**, because the core locks up on an
exception taken inside an unretired one ([below](#what-the-s31-demands)). The
vector sends an exception from U to `espix_um_trap`, which `mret`s at once into
`espix_um_kentry()`, with the user's registers where the vector saved them and
the stack below them. There the syscall, page fault or fault runs as ordinary
task code: it can block, sleep, take the FPU through IDF's lazy trap, or end the
process. `espix_um_resume()` then `mret`s back to U.

- **The entry swaps `mscratch` with `t0`**, never with `sp`, which IDF's hardware
  stack guard checks on every write. `mscratch` holds the thread's kernel stack
  top while it runs in U, and 0 in M.
- **On entry from U**, `satp` is set to bare and `gp`/`tp` are reloaded for the
  kernel. The IPC interrupt saves the app's `satp` and puts it back; it returns
  without `espix_um_return()`, so it cannot deliver a signal, and a nudge to the
  other core is `vPortYieldOtherCore()`, whose exit is the patched one.
- **Interrupt frames are 160 bytes and carry the task's privilege.** Interrupts
  reach U-mode regardless of `mintthresh`, so FreeRTOS preempts an app with no
  extra work, and the exit returns to whichever privilege the frame says.
- **Every exit writes an `mcause`** whose MPP, MPIE and level agree with where it
  returns: the CLIC keeps them there, and `mret` uses them.
- **A thread's FP state is its own** (`fpu[33]` in its thread). An entry from U
  with FS dirty saves it: a trap in `espix_um_kentry()`, an interrupt in the
  vector before `rtos_int_enter`. The exit to U loads the thread's `satp`, flushes
  a stale ASID, and loads its FP state with FS clean, after saving the registers
  of any kernel task IDF holds in the FPU lazily. A thread that never ran FP code
  returns with FS off, and its first FP instruction traps to espix, ahead of
  IDF's coprocessor checks, for zeros. Signal frames, `fork` and `exec` carry,
  copy and clear it.

**User pointers go through a software page walk**, a page at a time, mapping an
untouched page on the way. A file's `read`, `write`, `pread` and `pwrite` copy
through a kernel buffer of up to 64 KB, so the filesystem sees the app's sizes,
not pages. The dispatcher runs in the calling thread's task, on
its kernel stack, with interrupts on, so a syscall that blocks is an ordinary
FreeRTOS block.

### Faults

Exceptions from U-mode are routed before IDF's panic path:

| cause | goes to |
|---|---|
| `ecall` from U (8) | the syscall dispatcher |
| page fault (12, 13, 15) | map on touch, copy-on-write, stack growth, or SIGSEGV; a page the pool cannot fill is SIGKILL, reported as out of memory |
| access fault (1, 5, 7) | SIGSEGV or SIGBUS |
| illegal instruction (2) | an AMO the loader replaced, done here; else SIGILL |
| breakpoint, misaligned | SIGTRAP, SIGBUS |

A fault no handler takes is reported with the trap's registers and the library
each of `pc` and `ra` is in:

```
testsprite2: Segmentation fault (pc 0x6ff26abc, address 0x65beb000)
testsprite2: ra 0x6ffd6df8 sp 0x7ffff8d0 fp 0x0002bf60
testsprite2: pc in /lib/libc.so +0x4cabc
testsprite2: ra in /lib/libSDL2.so.2 +0x97df8
```

`addr2line -e build-libc-<target>/split/libc.so 0x4cabc` (and the library's own
build directory for the `ra`) names the function. An app built with
`-DCMAKE_BUILD_TYPE=Debug` keeps frame pointers, so its own frames can be walked.

An app's pages come from the kernel's frame pool, shared with everything else,
with no per-app budget yet ([APP-MEMORY.md](APP-MEMORY.md)): an app that grows
past the free PSRAM is killed at its next touch rather than seeing `malloc()`
return NULL. The pool stops short of the last `CONFIG_ESPIX_UM_FRAME_RESERVE_KB`
(256 KB), so the desktop, the VNC server and the rest keep a cushion; a refused
frame is logged with the pool and heap state:

```
umode: frame_alloc(fill): no frame: chunks 42, free frames 0, psram 259/70 KiB, internal 88 KiB
```

### Syscalls

**A number in `a7`, arguments in `a0`-`a5`, the result in `a0`**, negative errno
on failure: Linux's rv32 calls, by its numbers, with its arguments, values and
structures (`read` 63, `statx` 291, `futex_time64` 422). From 2048 are espix's
own, for what Linux has no call for (the screen, sound) or does in libc (name
lookup, the user database).

- **The kernel keeps its own values, and converts.** errno, open flags and clocks
  are the toolchain libc's in the kernel, poll's bits and `termios` IDF's, and
  sockets lwIP's; `linux_abi.c` has the tables. errno is converted once, as a call
  returns, and the rest where each call reads or writes it. Signals need no
  table: the kernel numbers them as Linux does (`espix_kernel/include/signal.h`).
- **`testapp linuxabi` checks it**, with raw calls and Linux's literal numbers.
- **The list is `include/espix_syscall.h`**, two X-macros (Linux's numbers,
  espix's own) that the kernel's dispatch and `libespix`'s numbers come from.
  `tools/syscalls.py` checks each Linux number on every build and keeps the table
  in [POSIX.md](POSIX.md#syscalls) and `<sys/syscall.h>`'s `SYS_` names.
- **An app's `.note.espix` carries the ABI version** it was built for, and `exec`
  refuses another, so an app built before a renumbering is told to be rebuilt.
- **The table holds only kernel work**, since libc is inside the app: files and
  directories, sockets and poll, processes, signals and identity, time, memory,
  the futex, gfx, audio and espix's drivers. A result the kernel would point into
  its own memory for (a name lookup) is copied into a buffer the app passes.

**Each process has its own descriptor table**, as on Linux: the lowest free
number for each open, 0-2 the process's streams, and behind each a kernel
descriptor, directory or socket. `dup2` onto 0-2 redirects them; a socket's
descriptors share it and its `O_NONBLOCK`. The table is closed before the
kernel's owned-descriptor sweep, while its numbers are still the process's.

**A Unix socket is the kernel's own** (`unix.c`), with no descriptor of lwIP's or
IDF's behind it. A message waits in its receiver's queue in memory of its own, so
an idle connection holds some 200 bytes, and a queue takes 64 KB before its senders
wait. Its name on `/` is a file that holds a number, marked as a socket in the mode
attribute, as a symbolic link is; on ext it is the inode. A rename keeps the number,
and a name whose socket has gone is refused. A message that carries
descriptors holds each until it is received, and sockets that only such messages
hold, sent into one another and forgotten, are found and closed, as Linux's
garbage collector does.

**A blocking call waits where a signal can end it.** lwIP's socket is always
non-blocking; a call the app made blocking waits in lwIP's own `poll()`, on a
semaphore each thread has, and Unix sockets and signals give that semaphore too.
`poll()` and `select()` do the same when all they ask about is sockets: 80 µs a
wait, against up to 1 ms in `esp_vfs_select()`, which still serves devices and
terminals, beside the process's wake eventfd. A signal gives the semaphore or
writes the eventfd: a due handler ends the call with EINTR (restarted under
`SA_RESTART`, except `poll`), a stop parks the thread inside the wait, and an
ignored signal leaves it waiting. `SO_RCVTIMEO` and `SO_SNDTIMEO` are the
kernel's to keep. A regular file in `poll` is always ready. stdin on a terminal
is its tty, for `read` and `poll` alike, so VMIN, VTIME and canonical lines are
the tty's.

### The screen and audio

`espix_gfx.h` and `espix_audio.h` are the interface in both builds. A U-mode
app's `libespix` makes them syscalls on handles its process holds, eight at most,
each the screen, a window, a surface or a stream. A call on a handle holds a
reference, so a handle one thread frees goes when another's call on it returns,
and what a process holds when it ends or execs is freed then.

- **A surface's pixels are lent to the app.** The kernel allocates them
  page-aligned in PSRAM, zeroed, and maps them whole below `0x7B000000` with
  their PTEs marked lent (a software bit), so the table never frees them. The app
  draws where the PPA reads, and a present is one syscall. Freed, the surface is
  unmapped at once and released when no kernel call or window holds it.
- **`espix_gfx_attach()`** makes a surface a window's content, as a Wayland
  compositor shows a client's buffer: the desktop composites it with no copy.
- **The screen's own lock** (`espix_gfx_lock`) is a surface the screen's size,
  copied to the canvas on present.
- **An audio write waits while the ring is full**, 50 ms at a time with a look
  for a signal between, so a kill ends it at once; after a second with no room it
  returns 0, as an M-mode write does. A stream belongs to the process.

## Libraries and the app side

### Shared libraries

**An app names the libraries it needs, and the kernel links them at `exec`**
(`umode_dl.c`), as Linux's `ld.so` does from user space. The files are standard
ELF: an app is linked against `libc.so` (`DT_NEEDED`, a PLT and GOT, `-z now`)
and stays an executable at `0x10000`.

- **Found by name**, in `/lib` and then `/usr/lib`, breadth first, each once.
- **Loaded once.** A library's file is read when the first app needs it, and its
  pages are kept while any process maps it and 30 seconds after the last. A file
  replaced since gives the next app the new one.
- **One base for every process**, chosen at first load in the libraries' window,
  so its text is the same frames everywhere. Its data is a template each process
  copies a page of when it first writes it; its bss is zero pages as touched.
- **Bound by name**, every reference at once: the executable first, then each
  library in load order, so an app's own `malloc` replaces libc's. Relocations
  are RISC-V's `RELATIVE`, `32`, `JUMP_SLOT`, `COPY` and the TLS ones; text
  relocations are refused, and a library's AMOs are done in the kernel as an
  app's are.
- **One static TLS block**: the executable's at `tp`, then each library's.
- **A failure names what is missing**: `/lib/libq.so: not found`, or
  `symbol getpgrq not found (needed by /bin/app)`, and the process does not start.

**A process starts as on Linux**: `sp` at argc, then argv, envp and the auxv
(`AT_PHDR`, `AT_ENTRY`, `AT_PAGESZ`, `AT_RANDOM`, `AT_HWCAP`, `AT_EXECFN` and
the rest). espix adds `ESPIX_AT_DL`: the objects loaded, with their program
headers, bases and TLS offsets (`struct espix_dl`, `espix_syscall.h`).
`libc.so`'s start (`libespix/start.c`) sets up TLS from it, runs each library's
constructors and then the executable's, and their destructors at exit;
`getauxval()` and `dl_iterate_phdr()` read it. A `-static` app gets the same
start and the one object.

**A position-independent executable** (`-fPIE -pie`, an `ET_DYN` marked
`DF_1_PIE`) is relocated as a library is, to `0x10000`. A plain shared object is
an M-mode app.

The other libraries espix builds are `/lib/liblvgl.so.9`
(`tools/build-lvgl-so.sh`, [apps/README.md](../apps/README.md#lvgl-apps)) and,
for apps that ask, SDL2's ([SDL.md](SDL.md)).

### The app side

**A U-mode app has a libc of its own**, as on Linux: `/lib/libc.so`, all of
espix's build of picolibc (`tools/build-libc.sh`) with `libespix`
(`user/libespix/`), espix's OS layer, inside it, as musl's `libc.so` holds its
own syscalls. The kernel's libc cannot be shared: its state (stdio, `errno`,
`strtok`, time results) is kernel memory. `libespix` provides:

- `crt0` and `crt1`, in the app: the entry, which hands `main` to `libc.so`;
- the calls picolibc's POSIX layer makes (`read`, `write`, `open`, `sbrk`...) as
  `ecall` wrappers; stdin, stdout and stderr on fds 0-2; TLS through `tp`, `errno`
  in it;
- POSIX threads and their locks, on the kernel's threads and futexes;
- signals: `sigaction`, masks, `alarm` and `setitimer`;
- sockets, `poll` and `select` (over `poll`), name lookup, `getifaddrs`, the user
  and group database, `getrandom`, and `syslog` to `/dev/log`;
- processes: `fork` (with `pthread_atfork` and libc's lock held across it),
  `vfork`, the `exec` family with a `PATH` search, `wait`, pipes, sessions and
  groups, `umask`, and weak `posix_spawn`, `system`, `popen` and `daemon`;
- Linux's values in picolibc's headers (`tools/picolibc-linux-abi.patch`: errno,
  `fcntl.h`, `signal.h`, clocks; `tools/picolibc-ino64.patch`: `ino_t`), and
  glibc's words for each error;
- headers picolibc lacks (`sys/socket.h`, `netinet/in.h`, `netdb.h`,
  `semaphore.h`...), and in `user/include/common` the ones M-mode apps get too
  (`syslog.h`, `ifaddrs.h`, `dlfcn.h`, `poll.h`).

**`tools/espix-cc` compiles and links an app**, as `musl-gcc` does for musl, with
the kernel's 64-bit `off_t`, no `cm.popret`, and the barriers and spinlocks
picolibc's headers leave out. It defines `ESPIX_POSIX_APP`, and
`ESPIX_UMODE_APP` or `ESPIX_NOMMU_APP` for source that must tell the chips apart.
`-static` links `libespix` and all of libc into the app instead. App source
includes only standard headers. `cmake/espix-uapp.cmake` is the CMake toolchain
file over it: every app under `apps/`, and the test app, is a plain CMake project
built by `tools/build-apps.sh`, for either chip (`-DESPIX_TARGET=esp32s3`).

**The loader chooses by ELF type**: an executable, or a position-independent one,
is a U-mode app; a shared object is an M-mode one. hello, plasma, Doom and
mosquitto are POSIX apps on both chips. neopixel, an IDF project whose RMT
callbacks run in an interrupt, is the one app that is not, and runs on the S3
only.

## What the S31 demands

Rules this silicon imposes, each handled where noted. The HP CPU, PMS and cache
chapters are still unpublished in TRM v0.2.

- **An exception taken while an earlier one is unretired locks the core**, even
  another task's: the second traps inside the first's handler, the core stops
  with interrupts dead, and the watchdog resets the chip. Hence the immediate
  `mret` into `espix_um_kentry()`. After the reset the boot log shows each core's
  last two traps from the debug-assist lockup monitor, which survive a CPU reset:
  **trap 1 is the first exception, trap 0 the second** (TRM v0.2, Debug
  Assistant).
- **A U-mode AMO can lose an update** against an AMO on the same word from the
  other core: a two-core `amoadd` loop loses up to 3 in a million, and a clean run
  proves nothing unless `sched_getcpu()` shows both cores. LR/SC and M-mode never
  do. So the loader replaces each AMO in an image's code with `unimp` and keeps a
  table of addresses and instructions; the illegal-instruction trap looks `mepc`
  up, does the operation as LR/SC, puts the old value in `rd` and resumes, about
  1,150 cycles. `espix-cc` compiles without Zaamo, with a compare-and-swap for the
  exchange that GCC 15 gets wrong then (`user/include/espix_builtins.h`; GCC 16 has the
  fix). `uapp amo` checks it from both cores; with
  `CONFIG_ESPIX_UM_AMO_TRAP` off it measures the hardware. Code an app generates
  at run time is not rewritten.
- **RV64 AMOs do not trap.** `amoadd.d` and the rest run in U-mode, return
  garbage and clobber a register, so code meant to trap uses `unimp`.
- **`cm.popret` deadlocked libespix's mutex**: four threads on one deadlocked in
  7 runs of 10. IDF builds the kernel with `-mno-cm-popret`, and `espix-cc` builds
  apps the same way.
- **An `MPRV` access to an invalid PTE stops the hart without a trap**, so the
  kernel never uses `MPRV` and walks user pointers in software.
- **`fence.i` does not clear the I-cache**; `esp_cache_msync` does, for an app through
  `riscv_flush_icache`, which `__builtin___clear_cache()` calls.
- **IDF's lazy FPU trap takes FLW and FSW** as a task's first FPU instruction
  (`umode flw`), although its EXT_ILL workaround is built for the P4 only. It
  serves kernel code; U-mode never reaches it.
- **Only core 1 has PIE and the hardware loop** (`xespv`, `xesploop`), and IDF
  pins a task that uses one to core 1 for good, so apps are built without them
  and run on either core.

### Unknowns

Why a U-mode AMO is not atomic across cores, and why `cm.popret` broke the mutex,
are not known; both may be rev v0.0 silicon. TRM v0.2 says of atomics only that
HP and LP cores can share them in LP SRAM alone.

- The AMO fault needs U-mode execution: data translated at U privilege (`MPRV`)
  is clean, which leaves translated instruction fetch or the core's mode. A lead:
  S-mode code with `TEE_SUPERVISOR_PRIV_SEL` set and clear, to tell the bus's REE
  path from the core. ESP-TEE, Espressif's own U-mode world, runs on single-core
  chips only.
- For Espressif: both, with `uapp amo` as the reproducer, and whether the S31
  shares the popret issue IDF flags on the C5, C61, H4 and P4
  (`SOC_CPU_ZCMP_POPRET_ISSUE`).
- Both were measured before IDF v6.1.1, which raises the S31's core voltage
  (dbias 26 to 28) and turns PVT off by default. Recheck them on it.

### Beside an S31 Linux port

[annoyedmilk/esp32-s31-linux](https://github.com/annoyedmilk/esp32-s31-linux)
runs Linux in S-mode on core 1, OpenSBI in M-mode, and IDF on core 0. Where the
two meet the same silicon:

| | that port | espix |
|---|---|---|
| leaving a trap | `handle_exception` `sret`s to itself before its handlers: only `sret` lowers the CLIC level | the trap `mret`s into `espix_um_kentry()` before any work |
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
| `mmap` | a block of the process's own memory, the size asked, or one that all who map a file shared use; no `MAP_FIXED` | pages, mapped on touch |
| `fork` | ENOSYS, as on a Linux without an MMU | copy-on-write |
| `vfork` | the child runs on the parent's task until it execs or exits | the child borrows the address space |
| `exec` | the new program loads on the process's own task, in place | the same, in a fresh address space |

The S3 does not get isolation, asynchronous signals, growing stacks or
copy-on-write; tests that need them skip there. An app's fault ends only the app
on both (`37-faults`).

**libc is split.** Without an MMU a library can have per-process data only with
the compiler's help (Linux uses FDPIC, which Espressif's Xtensa GCC lacks), so
the S3's picolibc is split (`tools/libc-split.py`). What owns data or allocates
(stdio's streams, `getopt`, `TZ` and `localtime`, `atexit`, `environ`, `fopen`)
links into each app. Pure code (the `printf` and `scanf` engines, strings, math,
`qsort`) is one `/lib/libc.so`, kept 30 seconds after its last app. An app's
`.note.espix` names the `libc.so` build it was linked against, and another build
is refused at `exec`. An app's own libc and libespix are linked hidden; what it
leaves undefined resolves to `libc.so` first, then the kernel's tables. `errno`
is a call the kernel answers per thread, the allocator is the kernel's
per-process arena, and libc's locks are mutexes of the process.

**Other libraries** (`DT_NEEDED`) load the same way, their names bound before
`libc.so`'s. One with state keeps it per process through
`espix_proc_libdata(key, size)`, a zeroed block in the process's arena: LVGL's
`lv_global_t` is one (`user/lvgl/lv_global_espix.c`).

**Sizes.** `espix-cc -static` links all of libc into an app on either chip.
`libc.so` is 187 KB of code on the S3 and 391 KB on the S31, which holds all of
libc and libespix. An S31 app carries a PLT entry, a symbol and a relocation for
each libc function it calls. Read-only segment, in bytes:

| app | `-static` | with `libc.so` |
|---|---|---|
| hello | 12,000 | 986 |
| plasma | 13,248 | 1,957 |
| doom | 263,704 | 246,896 |
| mosquitto | 217,816 | 187,116 |
| testapp | 62,248 | 34,728 |

**A mapping is a block of the process's memory**, exactly the length asked,
aligned as `malloc`'s, and given back whole by `munmap` (a part is EINVAL). A
file's bytes are read in when it is mapped; a shared writable mapping is written
back by `msync`, `munmap` and exit, and is not coherent with `read`, `write` or
another mapping between those. `mprotect` enforces nothing, `MADV_DONTNEED`
zeroes a private anonymous range, and `mincore` reports every page resident.

**`exec` and `vfork`.** `exec` ends the process's other threads, keeps its pid,
parent, descriptors not marked close-on-exec and ignored signals, gives back its
arena, mappings and image, and loads the new program on the same task.
`environ` is the app's own, so what `setenv` changed is what `execv` passes on.
`vfork()` is a macro in `unistd.h`: a `setjmp` in the caller's frame, then a
syscall that makes the child a process of its own (pid, descriptors, signal
actions) on the parent's task and memory. The child's `exec` starts its program
on a task of its own, its `_exit` ends it, and either way the parent resumes at
the `setjmp` with the child's pid. `mosquitto -d` fails with "Error in fork:
Function not implemented", as on a Linux without an MMU.

**Threads are IDF's pthreads** behind the ABI, with Linux's errors; their locks
are `libespix`'s own, as on the S31. **Atomics are calls**: the chip's
compare-and-swap does not hold against the other core in PSRAM, where an app's
memory is, so `espix-cc` has the compiler call `atomic.c`, which is the kernel's
compare-and-swap under a lock (1.4 µs) and everything else made of it.

**Signals are the same calls as in U-mode**, but a handler runs when the app
calls in, which every syscall's return is, in place on the calling thread's
stack, and with no `ucontext_t`. A syscall runs on the calling thread's own
stack too, so a thread gets 16 KB in PSRAM unless the app asks for a size, and a
size it asks for gets 8 KB more. A kill the app does not answer ends it at its
next syscall, as SIGKILL would, rather than by deleting its task.

**The main stack is one block, sized when the app is linked**, as FDPIC's loader
sizes it from `PT_GNU_STACK`. `-Wl,-z,stack-size=N` asks for N bytes; less, or
nothing, gets 16 KB in PSRAM. Every syscall runs on it too, so N covers the
kernel's frames: htop asks for 32 KB (it reaches 22) and Doom for 256 KB. Nothing
guards its end. An overrun damages the heap block below it, which the `heapdebug`
profile reports with the block's owner (`crash heap` shows one), and a process
that exits with less than 512 bytes of its stack unused is named in `dmesg`.

**An IDF-built app** (`project_elf`, neopixel) links the same libc through
`cmake/espix-app.cmake`, on the S3 only, and compiles with that libc's headers.
IDF's socket headers inline `socket()` and the rest to lwIP's names, with lwIP's
values; libespix answers those names with the process's own sockets, and
converts.
