# espix roadmap

Work espix might take on, and what each would cost. Nothing here is a promise;
the point is that the reasoning survives, so a decision to build something is
not made from scratch every time.

Two neighbouring documents: [KNOWN-ISSUES.md](KNOWN-ISSUES.md) for behaviour
that is already implemented and will still surprise you, and
[UPSTREAM.md](UPSTREAM.md) for defects that belong to ESP-IDF and its
components rather than to espix. [ARCHITECTURE.md](ARCHITECTURE.md) covers why
things are as they are.

## Processes

- **A fault in an app's own code ends the app, on chips without U-mode.** The S3,
  and M-mode apps on the S31, reboot on any fault today. When the faulting pc is
  inside the app's loaded image, the app holds no kernel lock, and everything it
  holds is per-process and released at exit (arena, fds, threads). So the
  exception handler can send the task back out with its pc at the app's exit
  path, as U-mode's kick does on the S31 (Xtensa: EPC, then `rfe`), and the app
  ends itself in task context with 139: no reaper task, no reboot. A fault in
  kernel or IDF code still reboots, and a wild write that does not fault is
  still unseen, as on nommu Linux. The same redirect, at an interrupt's exit
  with the pc in app code, would let a kill end a computing M-mode app without
  deleting its task, and `exit()` from a thread end the whole process. On the
  S3 the native compare-and-swap does not work on PSRAM (IDF emulates it under a
  lock, `CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND`), which any futex-based
  lock there has to go through.

- **Signals at any instruction for M-mode apps.** U-mode's detour (M4) needs
  no MMU, only a test that the app holds nothing: at an interrupt's exit with the
  interrupted pc inside the app's image, the return can go to a trampoline that
  saves the whole context on the app's stack, runs the delivery as task code and
  restores it. A compute loop's handler, SIGSTOP and Ctrl-Z, and a kill without
  deleting the task would then work on the S3 too; a pc in libc or the kernel
  keeps today's delivery points. RISC-V parts (M-mode apps on the S31, the C and
  P series) can reuse U-mode's frame; on Xtensa the register windows must be
  spilled first, as FreeRTOS's context switch does.

- **`vfork()` and `daemon()` without `fork()`.** Copy-on-write needs the MMU,
  but the two common uses of `fork()` do not. `vfork()` then `exec()` can run as
  nommu Linux runs it: the child borrows the parent's task until it execs or
  exits, which a `setjmp` at the `vfork()` and a spawn at the `exec()` give.
  `daemon()` needs only to leave the session: the shell sees an exit 0 while
  the process carries on as init's child, so `mosquitto -d` would daemonise on
  the S3 as M8 makes it on the S31.

- **The privilege model: changing credentials, then capabilities.** A process
  keeps the uid and groups it started with (`espix_proc_info_t`, read lock-free
  by every permission check). First, `setuid()`, `setgid()` and `setgroups()`
  with Linux's rules (root may become anyone, anyone else only itself) and
  libespix's `initgroups()`: what a daemon calls to drop root, and what retires
  mosquitto's seam (`apps/mosquitto/components/mosquitto_espix/`). Then
  `capset()`, which needs a capability set per process that privileged checks
  consult instead of `uid == 0` (`capget()` answers from the uid today); then
  saved uids and set-uid executables.

- **`dlopen()` for M-mode apps.** elf_loader has one
  (`CONFIG_ELF_DYNAMIC_LOAD_SHARED_OBJECT`, on), which loads a module and
  resolves it against the ABI tables; apps get only stubs today. A plugin also
  calls back into the app that loaded it, so the app's own symbols would have to
  resolve too; then mosquitto's plugins load as they do on Linux.

- **Libraries built with the kernel, served as files.** Code the firmware
  already carries could reach apps as a library with no build or package step of
  its own, as Linux's vDSO does. On the S3 the loader can satisfy a library's
  name from kernel tables, with no file at all; on the S31 the code must run in
  U-mode, so it is an image built with the firmware, kept in flash, synthesised
  under `/lib` the way `/proc` is, and mapped as `libc.so` is. A minimal
  libsensors over the thermal zone is the first candidate; until a second app
  wants it, htop carries its own (`apps/htop/sensors/`).

- **Load an M-mode app without holding its file.** `exec.c` reads the whole
  file, then relocates, so a load peaks at the file plus the loaded image (about
  700 KB for doom or htop). elf_loader's `esp_elf_relocate_source()` reads
  headers, sections and relocations through a callback instead.

- **Decode an M-mode app's crash PC.** elf_loader can keep an unstripped
  `.debug` companion per build (`ELF_LOADER_KEEP_DEBUG_ELF`), and its
  `tool/elf_addr2line.py` maps a PC back given the runtime base
  (`esp_elf_runtime_base()`). The app-fault report would print the base, and a
  host target would decode it.

- **`mmap()` for M-mode apps, as nommu Linux has it** (U-mode apps have the
  real one). An anonymous mapping is a page-aligned block of the app's arena; a private file mapping is the file read into one;
  `MAP_SHARED` writes back on `msync()` and `munmap()`. Nothing is mapped on
  touch and nothing is shared between processes, but code written for
  `mmap()` runs.

- **Unpin M-mode apps from core 1.** `exec.c` pins every M-mode app to core 1
  (`910501e`) because "the toolchain vectorises every translation unit", so an
  app's first PIE instruction on core 0 would trap, and IDF's migration of the
  task faulted once (`mcause 0x2` in `rtos_pie_used_cpu0`). Today's binaries
  contradict the premise: doom, mosquitto, plasma, hello and testapp contain no
  PIE or hardware-loop instruction, and the firmware holds 34, all in FreeRTOS's
  own PIE save routine. The `-march` flag permits them; the compiler does not
  emit them unasked. Unpinned, an app and its threads would use both cores. IDF
  documents the migration as supported (a task's first PIE instruction on core 0
  moves it to core 1 and pins it there), except inside a critical section or an
  ISR, where it aborts. What to check first: what the old fault really was
  (IDF's PIE test also matches the base `OP` opcode on core 0), then the suite
  with apps unpinned, then build apps without `xespv`/`xesploop` so a stray
  one cannot appear. U-mode apps are built that way and are unpinned.

- **A fairer scheduler.** IDF's FreeRTOS is fixed-priority and preemptive,
  with round-robin time slicing between tasks of equal priority, 25 priorities,
  and no way to plug in another policy. Amazon's SMP FreeRTOS kernel is the
  other variant IDF carries, and it adds `vTaskCoreAffinitySet()`, but IDF
  enables it only for the original ESP32, marked as under development. So
  Linux-like fairness would be espix's own: a periodic pass that moves each
  app's priority within a small band by its recent CPU use, as the 4.4BSD decay
  scheduler did, with `nice` as the bias. `vTaskPrioritySet()` is all it needs.
  The same pass could move unpinned tasks between cores, since a task's core
  cannot be changed after creation; on the S31 apps are pinned to core 1 today
  because only that core has PIE.

- **User mode on the S31 (R-P8.6).** The spike is done: the `umode` command
  (S31 only, `cmd_umode.c`) builds a small Sv32 table, `mret`s into U-mode and
  traps back. Measured on rev v0.0 at 320 MHz:

  | what | result |
  |---|---|
  | `mret` into U, `ecall` back to M | 37 cycles |
  | U-mode page fault to the M handler | 32 cycles |
  | TLB miss, tables in SRAM or cache-hot PSRAM | +11 cycles (19 vs 8) |
  | TLB | ~10-entry first level, then ~128 entries at +2 cycles |
  | `satp` write / plus full `sfence.vma` | 12 / 85 cycles |
  | ASIDs | 9 bits; entries tagged, kept across switches, ASID-only flush works |
  | A/D bits | software's (Svade): a clear bit faults |
  | isolation | unmapped, no-U, W on R-X, X on RW-, M-mode CSRs: all trap |

  What a real implementation has to deal with:
  - **PMP cannot help**: the IDF locks all 16 working entries at boot.
    Isolation has to come from the page tables.
  - **`cpu_apm` closes flash and PSRAM to U-mode.** Region 0
    (`0x40000000-0x5fffffff`) is TEE-only (`0x7000`), and U-mode is REE: a load
    is an access fault until REE bits are added. APM state survives a software
    reset.
  - **Interrupts reach U-mode regardless of `mintthresh`**, straight into IDF's
    vector on whatever `sp` U had. FreeRTOS preemption therefore works as is,
    but the vector must switch to a kernel stack when it comes from U, and the
    threshold reads back changed after the round trip.
  - **An M-mode `MPRV` access that meets an invalid PTE stops the hart** without
    a trap (twice, same instruction); a permission fault traps normally. A
    kernel reading user pointers that way must check the mapping first.
  - The page-table walker reads through the D-cache (memory still held zero
    when the walk found the PTE), so tables in PSRAM need no writeback.

  [USER-MODE.md](USER-MODE.md) is the design built on these, and its milestones;
  M1 is done. The S3 has no MMU for it and stays as it is.

## Filesystem

- **Mode bits stored, never sniffed.** All twelve bits, the uid and the gid are
  stored -- one LittleFS user attribute, `ESPIX_FS_ATTR_POSIX` -- but only when
  something differs from the rule: `chmod` and `chown` write it, and a create
  writes it only where the creator asked for other than the rule would say
  (`espix_fs_claim()`, which skips the write to save a metadata commit and to
  stay clear of littlefs#1076, an attribute written to an open file). What
  espix creates itself and everything in the rootfs image has none. So most
  files have no stored mode, and `stat()` works one out: directories 0755, and a
  file 0755 only if opening it finds an ELF header (`looks_executable()` in
  `components/espix_fs/mode.c`). That open is most of a `stat` -- about 50 ms a
  file on the S31, 2.6 s of a 49-entry `ls -l`, and why the desktop's Files fills
  its sizes in from a task of its own. Linux keeps the bits in the inode,
  decides execute from them alone, and reads a header only at `execve()`; espix
  can do the same, because LittleFS already carries its attribute:
  - written at every creation: `open(O_CREAT)` and `mkdir()` store `mode & ~umask`
    and the creator's ids in the file's own first commit (LittleFS takes user
    attributes in `lfs_file_config`), which costs no extra write and is not the
    open-file case littlefs#1076 is about;
  - written into the image: `tools/make-fs-image.sh` builds through
    littlefs-python's API rather than its CLI and stamps each file from the
    source tree's own bits (`/bin` 0755, the rest 0644) and owner rule;
  - stamped once on a filesystem made before that, from the rule, so old ones
    converge and the rule is left for volumes that cannot store anything;
  - then `stat()` is LittleFS's stat and one attribute read, folded into one
    directory lookup in the port if two still show.

- **Owning the syscalls (option C), if the triggers arrive.** espix routes
  paths through ESP-IDF's VFS, which is enough for files but not for `select()`
  on one — that answers `ENOSYS` today. Owning the syscalls means implementing
  the libc entry points directly, with an fd table of espix's own, permissions
  at a single entry point, `/dev` nodes with real semantics, and no prefix
  matching to be surprised by. The obstacle is not files but **sockets**: lwIP's
  sockets live in IDF's table and are the reason `select()` matters at all, so
  this needs a mapping layer between espix's fds and IDF's socket fds before any
  file moves. Worth doing when device files need real read/write semantics,
  sockets must be selectable in the same set as open files, there are
  per-process bind mounts, or a second filesystem type that must not be
  reachable by path.

### The POSIX surface, and which layer would have to change

espix presents a POSIX-shaped interface over filesystems that are not POSIX and a
VFS that is not the kernel's, so some of what an app can call behaves differently
or not at all. This is the list, with the honest answer for each: a fix and the
layer it belongs to, or a choice and the reason.

| surface | espix today | what would change it |
|---|---|---|
| `fstat().st_uid`, `.st_gid` | still `0`, and marked in the code | the rule is path-based and a descriptor is not a path; the fix is to remember the path on the fd slot, or to leave it |
| `stat().st_blksize`, `.st_blocks` | plausible constants | a real value, or leave and document |
| `access()` on a path | not espix's to answer | implement in the VFS |
| `link()`, `symlink()` | unsupported | the VFS, then the lower filesystems |
| `select()` on a file | `ENOSYS` | a select in the VFS, or owning the syscalls (option C above) |
| `dup()`, `fcntl()` | partial | the VFS |
| `mmap()` in an M-mode app, `statvfs()` | absent | the VFS |
| `/dev/<device>` opened as a file | `EOPNOTSUPP` (a name, not a stream) | raw block I/O as its own feature |
| a volume whose device was pulled | `ENOSYS` from every operation | deliberate; `EIO` would need a refusing helper per op |
| `chmod`/`chown` on metadata-less FAT | refused | deliberate: there is nowhere to store it. `-o fmode=`/`dmode=` would *declare* a mode rather than store one — the item below |
| an fd's number | espix's own (128–159), not the lower fs's | deliberate; an fd is opaque, so nothing should care |
| `.` and `..` in a directory listing | absent; `..` still resolves in a path | the lower filesystem's doing; the VFS could synthesise them |

Two things this table is for. It is where a `ESPIX_NOT_POSIX:` marker in the code
points, so a reader can find out what to do rather than only what is wrong. And it
is the checklist that decides option C: when the rows saying *the VFS* outnumber
the rows saying *deliberate*, owning the syscalls stops being tidiness and starts
being the shortest path.

  Note this is a *precondition* for uniform permissions, not a nice-to-have
  beside them.

  **Why not extend ESP-IDF's VFS instead?** It has no hook of any kind —
  `esp_vfs.h` offers nothing to intercept with. Patching `$IDF_PATH` for *this* is
  a non-starter: it is shared by every project on the machine, where
  `managed_components/` is per-project and gitignored — and a behavioural change
  to core VFS code is not something to carry in a tree espix does not own. The
  real alternative is shadowing the `vfs` component with a patched copy in
  `components/vfs/`, which a project component may do — and that is
  *architecturally the better answer*, putting the check in `esp_vfs_open()` where
  Linux puts it and covering every mount with no routing code in espix at all. It
  is not first choice only because of what it costs: `vfs.c` and `vfs_calls.c` are
  ~58KB of core code that the console, sockets and eventfd all depend on, to be
  re-merged on every IDF upgrade. Worth revisiting if those eighty lines turn out
  to be wrong.

  Stage 2 did patch `$IDF_PATH` — for `fatfs`, not `vfs`, and the distinction is
  the whole reason it was acceptable: three *additive* functions and a refactor
  whose absence is a link error on the first build, rather than a change to core
  code whose absence would be a behavioural difference nobody would notice until
  it mattered. See [UPSTREAM.md](UPSTREAM.md) — the request goes there either way.

- **Mode-shaped mount options, the other half of what the rule does.**
  `mount -o uid=,gid=` already answers *who owns this volume* for a filesystem that
  keeps no owner of its own, which is what Linux's vfat driver takes `uid=`, `gid=`
  and `umask=` for. espix has the first two and none of the mode ones, so on a FAT
  or exFAT volume there is no way to say "what is here is executable": the rule
  gives `0644` to anything that is not an ELF, `chmod` is refused because there is
  nowhere to store it, and a shell script on a stick therefore cannot be run at all.
  `-o fmode=` and `-o dmode=` — with `umask=` being the same thing written the other
  way round — is a *declaration* rather than a store, and it slots in as tier 2 of
  the precedence in
  [ARCHITECTURE.md](ARCHITECTURE.md#modes-and-owners-the-filesystem-first-then-the-mount-then-a-rule):
  below a stored attribute, above the rule, which is where a mount's answer belongs.

  Small and self-contained — option parsing plus fields on the mount record, and the
  mode path already consults the mount for its owner.

- **Per-app export tables.** The other half of what the README used to call
  "per-app capabilities", and still open. espix publishes one fixed set of
  symbols to every app it loads; an app that has no business calling
  `esp_wifi_*` is handed it anyway. The loader resolves against a table, so
  subsetting per app is a matter of choosing which table, and the cost is
  deciding where the per-app policy is written down -- a manifest beside the
  binary, or something in the ELF itself.

- **`SERIAL=` in /etc/fstab, for the device rather than a volume.** The USB device
  serial is read already (`espix_usb_dev_t.serial`) and printed by `blkid`, so
  reading it costs nothing. It is the one identifier that survives a whole-disk
  `dd` clone, where `LABEL=`, `UUID=` and `PARTUUID=` all travel with the copy.

  What is not done is the question underneath it, rather than the reading: **a
  serial identifies a disk, and a rule mounts a volume.** `SERIAL=X` is
  unambiguous only for a superfloppy, and any real rule has to say which partition
  of that disk -- which means either a composite field (`SERIAL=X/1`) or a second
  column. One is a new spelling to learn, the other a change to the file's shape,
  and it is worth deciding deliberately rather than by precedence.

### The app ABI: what an app may name, and who answers for it

An app carries its own libc (libespix, libc's per-app part and `/lib/libc.so`),
and makes its OS calls through `espix_syscall()`. What it may name in the
firmware beyond that is a hand-written list: the allocator, threads and signals,
the screen and sound, and for an IDF project IDF's drivers, FreeRTOS and the C++
runtime. With no MMU that list is the sandbox: an app shares the address space
and can call only what it can name, so each entry is a decision with a reason.

elf_loader's own example tables are off, so espix is the one definition;
`tools/check-abi.py` fails the link on an entry an earlier table answers for.
The resolver runs before every table; that is the seam for a name espix must
*own* rather than merely allow.

How libc reaches apps ([USER-MODE.md](USER-MODE.md)) could come closer to
Linux's in three steps, each building on the last:

- **`libc.so` position-independent on the S31, bound by name at `exec`.** The
  S31's `libc.so` is an image at a fixed address (`0x6FC00000`), and apps are
  linked against its addresses. That needs no dynamic linker, its frames are
  identical in every process and so shared at no per-process cost, and calls are
  direct, with no GOT or PLT. The price is that each app is tied to one
  `libc.so` build. Position-independent, as on the S3 and on Linux, needs an
  in-kernel dynamic linker that maps the text shared and relocates only a
  per-process GOT and data page -- `elf_loader` relocates a whole private copy
  and cannot share text -- and a few percent of code size and call cost. It buys
  the standard model, apps that outlive a `libc.so` once the build-ID check
  becomes an ABI version as a soname is, and the virtual `libc.so` below.
- **The OS calls in the shared part.** On Linux libc makes its own syscalls.
  Here `tools/libc-split.py` keeps every libc member that calls the OS layer in
  each app, so the syscall stubs, and whatever reaches one, are copied into
  every app from libespix. On the S31 a stub is an `ecall` with no state but
  `errno`, which already goes through the hook slots, so the stubs could move
  into `libc.so` and take along the members that are private only for calling
  one; on the S3 they are calls into the kernel, bound once when `libc.so`
  loads. What owns data or allocates stays per app.
- **A virtual `libc.so` backed by the kernel's picolibc.** The kernel links
  picolibc too, so many of the pure functions apps share (strings, math,
  conversion) are already resident. `/lib/libc.so` could be a synthetic file,
  served as `/proc` is, whose symbols are the kernel's copies -- the case of
  *libraries built with the kernel* (Processes) that pays most. A build chooses
  it or the real file, and apps do not change, because they bind by name: S3
  apps already do; the S31 needs the first step, and the kernel's copies in a
  section of their own so U-mode is given those pages and no other kernel text.
  Only what the kernel already links can be offered (forcing more in costs image
  PSRAM for good), and only where the ABI matches the apps' picolibc, which is
  configured differently from the kernel's. Anything with state stays per app.
  The saving is up to `libc.so`'s size (187 KB on the S3) while apps run,
  against a file that is loaded only then.

### ext2/3/4, via a port rather than a library

The port is integrated: `components/espix_fs/ext.c` mounts ext2, ext3 and ext4
through espix's VFS, read-only by default and writable with `mount -o rw`, in
which case espix starts the journal itself. What remains is the failure path and
the surfaces that are not filesystem-specific.

**The error path is the part to prove, not to write.** Writes go through the
port's experimental extent implementation, and its own list applies in full:
mutation requires an active journal transaction, an unwritten extent returns
`ENOTSUP` on a create/write lookup, and *"these checks do not qualify the
implementation for arbitrary power loss, injected I/O failure, hostile-image
fuzzing, or all Linux-created extent layouts."* espix carries the port's
error-propagation patch — `ext4_fwrite()` overwrites an allocation error at its
`Finish` label, so the abort/commit decision could see the wrong value — applied
by `tools/patch-lwext4.py`, and belonging upstream rather than here. What a
patch cannot settle is the rest of that sentence: passing `e2fsck` is not
evidence that an injected write failure rolls back. That is testable here in a
way it was not for the port's author, because espix owns the BDL wrapper — an
adapter that fails the Nth write on demand exercises the abort path directly,
and the host closes the loop the port used:

    write on the device → umount → attach the stick to a PC → e2fsck -f -n

That is also the only way to check a journal replay after a pulled device, and
both need the stick attached, so they are tests for an OTG run rather than the
wireless suite. The injection aimed so far lands in the journal's own writes
rather than in `ext4_fwrite()`, which is why that A/B is still to be built.

**The default stays read-only**, for the reason `ext.c` opens with: a volume
mounted here may be somebody's only copy of something. A volume without a
journal cannot be mounted writable at all, which is reported rather than
downgraded to a silent read-only mount.

**The licence is a fork in the road rather than a detail.** lwext4 is GPLv2 with
exactly two GPL files (`ext4_xattr.c`, `ext4_extents.c`); the port's default
build compiles an **MIT** extents implementation and an xattr stub instead,
keeping both out and the firmware BSD-3/MIT. Selecting upstream extents instead
makes the binary GPL-2.0. The MIT extent code is the port's own "experimental"
replacement, verified depth-2 against `e2fsck` and `debugfs`.

**A real ext volume would still find these missing**, all model questions rather
than additions: `statfs`/`statvfs` as a filesystem-agnostic surface (the
capability is in lwext4's `ext4_mount_point_stats()`, but `df` reaches for
`espix_fs_stat_fat()` by name), hardlinks (lwext4 supports them; espix has no
`link()`), and symlinks (`symlink()`/`readlink()` plus resolution in the VFS,
which the tree has nowhere).

**And the 64-bit `off_t` did not reach the append path.** `cp` truncates and
streams, so copying in is unaffected, but appending past 4 GiB goes through the
same 32-bit stdio seek as an SFTP transfer and has the same fix — moving those
paths onto descriptors. See [KNOWN-ISSUES.md](KNOWN-ISSUES.md).

## Signals

- **An M-mode app's blocking socket calls.** A signal ends the sleep family,
  `pause()`, `select()` and `poll()` (through the per-process wake eventfd) and
  a read of stdin. An M-mode app's blocking `recv()` or `accept()` waits on in
  lwIP until data comes. A U-mode app's does not: `umode_net.c` keeps lwIP's
  socket non-blocking and waits in `espix_abi_select()`, and the same wrappers,
  published for `lwip_recv` and the rest, would give the S3 the same. A U-mode
  app takes a signal at any instruction; an M-mode app could at an interrupt's
  exit in its own code (Processes, above).

## SSH

- **More than one channel per connection.** `ssh -N -L` works, but a
  connection carries one channel for its life: `ssh -L` with a shell is
  refused, and each forwarded TCP connection takes an SSH connection of its
  own. The reader task already decrypts every packet and dispatches it
  (`ssh_rx_handoff()`), and each channel's input is its own tty or pipe; what
  is left is a table of channels keyed by the recipient id, a window each, and
  a task per channel beside the session's.
- **`ssh -R`, and `ssh -D`.** The other two directions. `-R` is a client
  asking espix to *listen*: the global `tcpip-forward` request plus
  `forwarded-tcpip`, and the listener side has no equivalent here at all. `-D`
  is a SOCKS proxy, which is `direct-tcpip` with the destination chosen per
  connection -- nearly free once `-L` exists, and it wants the same policy
  decision `ESPIX_SSH_TCPIP_FORWARD` already makes.
- **Rekeying.** RFC 4253 recommends new keys after an hour or a gigabyte;
  espix does neither, and worse, ignores a client that asks — so a long or
  high-volume session is dropped rather than degraded. Two things to know before
  starting: the client's KEXINIT buffer is freed as soon as KEX finishes, on the
  strength of nothing ever reading it again, so that lifetime has to be
  revisited; and strict KEX resets sequence numbers after NEWKEYS, which a
  second exchange must honour too.
- **An ed25519 host key.** espix offers exactly one host key algorithm,
  `ecdsa-sha2-nistp256`. OpenSSH has been steadily narrowing its defaults, and a
  client release that drops ECDSA would lock every user out with no recourse
  from the device side. Adding `ssh-ed25519` alongside means key generation,
  storage and signing work in `ssh_kex.c` and the host-key path, and changes the
  fingerprint users have already accepted — so it wants doing deliberately
  rather than in a panic. Worth noting that the *reason* this is on the list is
  that the neighbouring assumption already broke once: OpenSSH 10.3's KEXINIT
  outgrew a fixed buffer and every connection was refused with a message
  claiming no common algorithm. Algorithm lists are not a stable surface.
- **A session's memory — the ceiling that is arriving.** The sessions suite fills
  the connection limit and now finds the internal heap at or near zero: allocations
  fail, a session is dropped rather than refused, and the suite reports that
  instead of a limit. Not new — the low-water mark has been falling for a while,
  and the ext4 driver's 10 KB of `.bss` is only the latest bite (the figures are in
  `ESPIX_FS_EXT4`'s Kconfig help) — but it is now below the suite's own floor of
  20 KB free at eight connections.

  A full S31 run at `-j 4` takes the internal heap to 27-31 KB, from 115 KB at
  boot. Then sshd resets a few logins at key exchange (status 255), a spawn fails
  with `ESP_ERR_NO_MEM`, and an exec is refused as "Permission denied": the
  ELF-magic check in `espix_fs_mode()` cannot `fopen` the binary, so the file
  reads as not executable. That last one should say ENOMEM. At a 31 KB
  low-water, an `echo two >> file` between two other writes was also lost with
  no error (10-fs, seed 92866); a write that fails must say so.

  Which memory matters, because the fix differs. This is **internal DRAM**, not
  IRAM: IRAM is instruction memory and is already at its whole 16 KB, while what a
  session costs is stack and buffers from the internal heap — the figure `ps`
  reports. So the work is per-session: what a connection's task really needs, what
  is sized for a worst case that never happens, and what could live in PSRAM
  instead, with the usual exception for anything DMA touches or that sits on a
  latency-sensitive path. `CONFIG_ESPIX_SSH_MAX_SESSIONS` is the other lever, and a
  blunt one.

## Shell and console

- **`ls` lists only its last operand**, where Linux lists each; and `fstat`
  reports the filesystem's own permission bits, where `stat` reports espix's
  (a descriptor carries no path for the rule to answer from).

- **`kill -9` lets the app run to its exit.** espix asks first and deletes only
  a process that has not left 250 ms later, so a killed `cat` still prints its
  count on the way out; Linux's SIGKILL ends it where it stands. An M-mode app in
  a loop that never calls in, such as Doom's timedemo, is deleted that way from
  any kill, and ends with 137.

- **App start-up costs about 300 ms**, for a 25 KB app: resolving the command,
  the spawn and reading the image take about 80 ms each, and a file builtin
  (`cat`, `ls -l`) costs 50-70 ms more than `true`. The permission and account
  lookups are the first place to measure.

- **An SSH key exchange starves apps.** Connections run at priority 4 and apps
  at 3, so a login's key exchange (~200 ms of CPU) delays a woken app; under a
  loop of logins a 200 ms sleep took 500 ms.

- **A text editor.** There is none. `echo >` and `>>` cover `key=value` config,
  which is why it has not bitten yet, but anything larger wants an `ed`-style
  line editor. It is also why so much of espix's configuration ended up behind
  commands — `wifi connect`, `passwd`, `useradd` — rather than as files to edit.
  That is a reasonable shape for a device, but it should be a choice rather than
  what happens because there is no alternative.

- **Redirection and `VAR=x` with `&`.** `cmd > f &` and `FOO=1 cmd &` are
  refused. A redirection is a FILE on the session that every write is routed
  through, and the line closes it when it returns, so a job that outlives the
  line cannot have it. Linux's shape is the fix: the shell opens the target into
  the new process's own descriptors 0-2 and the process owns it from then on, a
  builtin as well as a program. With that, the session's redirect FILEs and the
  per-write routing in `espix_session_write()` go.

- **The service manager, closer to Linux's.** `/etc/units` is one line per
  unit (`once`, `always`, `every=`, `success=`, `requires=`), at most eight, and
  init polls each unit's pid once a second. Steps, cheapest first:
  - init reaps its children with `waitpid(-1)` when one ends, rather than
    polling: restarts are immediate, and no status can be missed;
  - more than eight units, and a restart delay that grows (`RestartSec`,
    `StartLimitBurst`) in place of the fixed five restarts;
  - per-unit `User=`, `WorkingDirectory=` and `Environment=`, so a daemon need
    not run as root from `/`;
  - unit files in a directory, with systemd's key names (`ExecStart=`,
    `Restart=always|on-failure|no`, `SuccessExitStatus=`, `Requires=`/`After=`,
    and a timer for `every=`), and `systemctl`-style `start`, `stop`, `status`
    and `enable`, so a unit or a habit from Linux carries over.

- **Commands that take the options and print the output Linux's do.** A script
  or a habit from Linux should work: `kill %1`, `ps -ef`, `ls -la`, exit
  statuses and the shapes of error messages. Each gap is cheap on its own; the
  work is a sweep of every builtin against coreutils, procps and bash, fixing
  what is cheap and listing what is not.

- **A terminfo database, then ncurses as a library espix provides.** htop
  builds its own ncurses with `xterm` and `xterm-256color` compiled in, and those
  compiled-in entries need two fixes (`apps/htop/build.sh`): a GNU-only sed in
  their generator, and `xterm-256color`'s 65,536 colour pairs cut to 256, as a
  narrow ncurses keeps them in 16 bits. Linux keeps them on disk instead:
  ncurses reads `/usr/share/terminfo`, and its reader caps a number that does
  not fit. So the first step is a small database on the rootfs (`xterm`,
  `xterm-256color`, `vt100`, `linux`, `screen`, `tmux`, `dumb`, a few tens of
  KB), compiled on the host from the pinned ncurses source, which drops both
  fixes. The second is ncurses built once, as libc is, and linked by `espix-cc`
  with `-lncurses`, so any curses app builds as it would on Linux and htop's
  build stops building ncurses.

## Platform

- **The S31 can use the flasher stub, and the Makefile should probably say so.**
  The S31 is a bringup target, so IDF's own Kconfig defaults
  `ESPTOOLPY_NO_STUB=y` (via `IDF_ENV_BRINGUP`), and `ed789e1` made the
  Makefile pass `--no-stub` to match. But esptool 5.4.0 and 5.5.0 both ship an
  S31 stub (`targets/stub_flasher/esp32s31.json`,
  `STUB_CLASS = ESP32S31StubLoader`), and a manual full-flash at 921600 used it
  successfully ("Stub flasher running"). So `--no-stub` is an IDF default
  espix inherited, not an esptool limitation.

  The change is small: drop `NO_STUB` for the S31 in the Makefile and set
  `CONFIG_ESPTOOLPY_NO_STUB=n` in `sdkconfig.defaults.esp32s31`, after which
  921600 is the combination actually measured on the bench rather than the
  untested ROM path. Left undone because it needs one serial flash on hardware
  to confirm, and the stub is also what allows the compressed download. The
  Makefile's per-target `BAUD` already carries 921600 for the S31; what is
  unverified is 921600 over the ROM loader.

- **A power-off that stays off, and a goodbye to whoever is connected.** The
  shutdown sequence refuses new work and stops everything espix controls, but
  it tells nobody: there is no `wall`, and NFSv3 has no message for it. Both
  are deliberate — the first wants a registry of SSH connections and the second
  wants a protocol that does not exist — and neither is worth doing before the
  sequence itself is.

  `poweroff` always arms the wake timer, too. Staying asleep until the power is
  cycled is the obvious option to add and is deliberately absent: on a headless
  board it is a one-way door, and the timer is what stops a device nobody
  remembers to unplug from being gone.

- **Let a loaded app have real IRAM.** `IRAM_ATTR` in an app compiles, links,
  loads, runs and does nothing: espix's ELF loader has one allocator for every
  section and, with `CONFIG_ELF_LOADER_LOAD_PSRAM`, hands out PSRAM regardless
  of the `exec` flag it is passed. The whole app is in PSRAM.

  Since XIP from PSRAM this is much less serious than it was — the usual reason
  to mark a handler `IRAM_ATTR` is surviving the cache being disabled during a
  flash write, and the cache is no longer disabled. What is left is timing:
  instruction fetch from PSRAM is slower and jitterier than internal SRAM, so a
  handler with a sub-microsecond deadline can still miss it.

  It matters because of what espix wants to run. A portable C app never asks for
  this and should not — it knows only `malloc()`, and where its code lives is a
  build option of the system it lands on. But **Arduino sketches** use
  `attachInterrupt` with `IRAM_ATTR` handlers as a matter of course, and
  **stock IDF examples** are written the same way; espix already ships one of
  the former (`apps/neopixel`, whose WS2812 routine is marked and does not get
  it). Both build and load today, silently short of what they asked for.

  The shape for a fix is already in the loader: `esp_elf_malloc()` takes an
  `exec` flag and its non-PSRAM branch already uses `MALLOC_CAP_EXEC`. It needs
  a section slot for `.iram1.*` allocated `MALLOC_CAP_INTERNAL | MALLOC_CAP_EXEC`
  — and note the loader captures sections *by name* and silently skips the rest,
  so an app whose link preserves `.iram1` today has that code dropped rather
  than misplaced. It also needs an app-side link that keeps the section: the
  shipped neopixel ELF has no `.iram1` at all, its functions having been folded
  into `.text`.

  Two costs to weigh before doing it. Internal RAM is the same pool as the heap
  (see [GOTCHAS.md](GOTCHAS.md)), so every app that asks for IRAM takes it from
  the memory that decides how many SSH sessions fit. And a per-app IRAM budget
  needs a policy — an app asking for 64KB of it should be refused, not obeyed.

- **An app's `malloc()` should prefer PSRAM, the way espix's own allocations
  do.** Today it does not: an app calls the firmware's `malloc`, which uses
  IDF's default policy — internal for anything under
  `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` (16KB), external above it. So a dozen
  small allocations in an app come out of the 145K of internal RAM that decides
  how many SSH sessions fit, while eight megabytes sit unused.

  espix already makes the opposite choice for itself where it matters —
  `conn_alloc()` asks for `MALLOC_CAP_SPIRAM` and falls back to internal — and
  the ELF loader puts every app *section* in PSRAM. It is only the app's runtime
  allocations that go the other way.

  The mechanism is now in place: publish `malloc`, `calloc`, `realloc`, `free`
  and `strdup` through `abi_resolver.c` the way `getenv` is, backed by
  `heap_caps_malloc(MALLOC_CAP_SPIRAM)` with an internal fallback. `free()`
  needs no override in principle — `heap_caps_free()` handles either region —
  but publishing it alongside keeps the pair legible.

  Three things to settle before doing it. A PSRAM buffer handed to DMA inherits
  the cache-alignment contract (see [GOTCHAS.md](GOTCHAS.md)), so an app doing
  its own DMA would need to know; small allocations from PSRAM are slower to
  reach than internal ones, which is why IDF's default is what it is; and a
  board with no PSRAM at all must fall back cleanly, which wants a build and a
  boot to prove rather than an argument. That last one is worth doing anyway:
  espix has never been built with `CONFIG_SPIRAM=n`, and XIP-from-PSRAM would
  have to come off with it.

- **Detect the flash chip and say which cache strategy the board can have.**
  espix ships `CONFIG_SPIRAM_XIP_FROM_PSRAM` because a flash write otherwise
  disables the cache and faults any crypto that is mid-`esp_cache_msync` — see
  [GOTCHAS.md](GOTCHAS.md). It costs PSRAM equal to the kernel's text and
  rodata, 3.2 MB on the S31 (of 16 MB), and 88ms of boot.

  `CONFIG_SPI_FLASH_AUTO_SUSPEND` is the better answer where it is available:
  the flash chip suspends an erase to serve a read, so the cache is never
  disabled, the code stays in flash and the PSRAM stays free. It is not
  available here, and whether it is available anywhere is a property of the
  board rather than of the chip family.

  ESP-IDF whitelists it **per flash chip ID**, in the `get_caps` of each
  `spi_flash_chip_*.c`:

  | driver | IDs claiming `SPI_FLASH_CHIP_CAP_SUSPEND` |
  |---|---|
  | GigaDevice | `0xC84016`, `0xC84017`, `0xC84018`, `0xC84319` |
  | Winbond | `0xEF4017` only |
  | generic driver | XMC-D (`0x46....`, and `0x20....` when its SFDP says so), FM (`0xA1....`) |
  | everything else, Boya included | none |

  So a DevKitC-1 may or may not qualify: the ESP32-S3-WROOM-1 datasheet does not
  name the flash vendor and it varies by production batch. A 16MB GigaDevice is
  on the list; a 16MB Winbond is not, because only the 8MB `0xEF4017` appears.
  This board reports `0x68`, Boya, and IDF's driver says "flash-suspend is not
  supported" in a comment before omitting the flag.

  On the S31 the win is largest: the kernel would run from flash and give its
  3.2 MB back. Flash and PSRAM share one cache there too, so without suspend a
  write still stalls both cores. The S31 board here reports `464018` (XMC), which
  IDF's generic driver treats as able to suspend. An S31 Linux port runs with
  auto-suspend, and had to turn off the core bus timeouts
  (`HP_SYSTEM_CORE_IBUS/DBUS_TIMEOUT_CONF`) because a PSRAM miss can wait behind
  a suspend. Cache misses to flash (DIO, 80 MHz) are also slower than to PSRAM
  (octal, 250 MHz).

  The shape of the work: a `tools/flash-caps.sh` that reads the ID off the
  attached board with `esptool flash-id`, matches it against IDF's own tables —
  *grepped from the SDK source rather than copied*, so it stays right as
  Espressif adds chips — and reports which strategy fits and which is
  configured.

  Two constraints, so the design is not re-derived later. It cannot be a Kconfig
  `depends on`: a build has to work with no board attached, which is how CI
  builds. And it should not prompt mid-build, for the same reason. A tool the
  developer runs, plus one line from `make flash` when the detected chip and the
  configured strategy disagree, is the shape that works.

- **USB host beyond storage.** Enumeration, identification, the partition table,
  superfloppy volumes and hotplug are done and shipped — see
  [USB-HOST.md](USB-HOST.md) — and what is left divides into things that are cheap
  and things that need a decision. Two of the original open questions are now
  answered: a PD hub does power the board *and* enumerate devices, and **two
  storage devices do not fit** — the S3 has a fixed pool of host channels and a
  hub plus one disk consumes almost all of them, so the second disk is refused
  while the first works. A keyboard costs two channels where a disk costs three.

  - **exFAT** is a patched dependency rather than a feature, and the one item
    here with a legal question attached: exFAT is covered by Microsoft patents,
    and FatFs's author has said a licence may be needed for commercial use.
    **That has not been verified against IDF or FatFs here** — no patent or
    licence text ships with the bundled FatFs — so it is a "check the terms
    first" item, not a "just enable it" item. The patch itself
    (`tools/patch-fatfs.py`, behind `CONFIG_ESPIX_FS_EXFAT`) and what it edits
    are in [USB-HOST.md](USB-HOST.md#roadmap-not-now).
  - **lwext4** for ext2/3/4 has landed — see
    [ext2/3/4, via a port rather than a library](#ext234-via-a-port-rather-than-a-library).
    A much later `lwntfs` is the same shape and still open; NTFS stays
    recognised-and-unsupported, because FatFs reads exFAT, not NTFS.
  - **GPT** is read in `host.c` beside the MBR walk, and what asked for it was a
    4TB Samsung T9 — three partitions behind a protective MBR, one unreadable row
    before. What is left of it is small: an entry's UTF-16
    partition name, and the disk's own GUID, neither of which is printed
    today — plus one real oddity, not yet chased down: reading the same
    entry-array LBA twice in one `gpt_read()` call, once inside a clean
    whole-array checksum sweep and once during the interleaved entry walk,
    gets two different answers on the T9, moments apart. All three
    partitions still list correctly either way, so it costs nothing today;
    see [USB-HOST.md](USB-HOST.md#roadmap-not-now) for what was checked and
    what the fix would be.
  - **Runtime role switching** (device ↔ host without a reflash) was rejected
    rather than deferred: it needs both stacks linked, which gives up the whole
    saving, and nothing has verified that the peripheral can be handed over
    cleanly at runtime.
  - **VBUS.** Whether a PD hub powers the board *and* enumerates devices is what
    [USB-HOST.md](USB-HOST.md) is there to find out. If power to the port turns
    out to need switching from the board, `boards/*.conf` is the only place
    per-board wiring can be expressed today and there is **no precedent in it**:
    those files carry flash size, PSRAM mode and a partition table, and nothing
    else.

- **OTA headroom on the rootfs.** `flash-ota` stages the new kernel on the 12 MB
  littlefs beside the system and the running kernel's known-good copy in /boot,
  and wants room for both plus 64 KB. Since the SMB work that no longer fits:
  the ceiling is about 3.43 MB of kernel and the kernel is 3.45 MB, so
  `flash-ota` removes the known-good copy when it must, and says so -- that one
  flash then has no rollback, and a kernel that does not confirm leaves the
  loader stalled until a serial flash. The kernel writes a new known-good copy
  once it boots. The fix belongs to the loader: stage a compressed image, keep
  one kernel and stream the other, or give the rootfs more of the 16 MB.

## Networking and time

- **A latency request, so a component that needs the radio can say so.** ssh,
  vnc, an sftp transfer, audio streamed over the network -- each of them is
  interactive and each of them pays for a power saving it did not ask for. The
  shape to copy is Linux's `PM QoS` and Android's `WifiLock`, because it is the
  same problem: the component knows what it needs, the subsystem knows what to do
  about it, and neither should know the other's details.

  Measured, and it is what makes this worth doing at all: the station's default
  `MIN_MODEM` costs **76 ms average and 46 ms standard deviation** pinging this
  board, against **4.9 ms and 2.0 ms** with the radio awake, and 4.1 ms / 1.7 ms
  on a cable. The radio is as good as the wire once it stops sleeping, so
  everything interactive has been paying a beacon interval per exchange for a
  saving nobody wanted. `wifi ps off` is the manual version; this is the
  automatic one.

  Three things decide whether it stays simple or becomes a liability, and they
  are worth settling before the first caller:

  - **A request is released by the task that made it.** A boolean leaks on every
    crashed session, and the radio then stays awake for good -- a silent battery
    and heat cost, and the classic `WifiLock` bug. Tying a request to a task and
    dropping it from the reaper is the same shape `task_gone` already has for a
    socket lock, so it cannot leak rather than being remembered not to.
  - **Count, do not flag.** vnc and ssh overlap, and the last one to leave is
    what turns it off.
  - **The vocabulary is the quality, not the mode.** A caller asks for low
    latency; espix decides that this means `PS_NONE` today and might mean TX
    power or a protocol mask later. An API that names `WIFI_PS_NONE` is a UI for
    IDF's API rather than a policy for espix's.

  Not decided: whether it should also cover Bluetooth coexistence while audio
  plays -- that would be an observation to make rather than assume -- and whether
  a short grace period before the last release is worth the state it costs, to
  stop the mode flapping during a pause in typing.

- **ESP-NOW, as a device rather than an ABI.** espix publishes lwIP sockets and
  the resolver to apps and nothing else, so the radio is unreachable from an
  app: no `esp_wifi_*`, no `esp_now_*`. USB-NCM makes that worth fixing, because
  a board whose uplink is the cable has a radio doing nothing — and ESP-NOW
  peers must sit on the station's channel while it is associated, so such a
  board can choose its own channel instead of inheriting the access point's.

  **Expose it as `/dev/espnow`**, not as exported symbols. An app opens it,
  writes a frame, reads what arrives; peers are configuration rather than API
  calls. That is what a Unix does with a radio, it keeps the ABI from growing an
  `esp_now_*`-shaped hole that every future app links against, and it makes the
  permission story fall out of the file mode instead of needing one of its own.

  It would be espix's **first device driver of its own** -- `/dev/uart` is live
  in this build but it is ESP-IDF's. An espix `s_nodes[]` entry is now listed by
  `ls /dev` and typed by `ls -l`, so a node for this would be visible as soon as
  it is added; only ESP-IDF's own `/dev/uart` mount remains unlistable (see
  [KNOWN-ISSUES.md](KNOWN-ISSUES.md)). The mode comes from the table, so
  `chmod` on it is refused by design rather than being a way to change it.

  Related to **Per-app export tables**: handing every loaded app a radio is
  exactly the thing that item exists to stop, and a device node is how the
  answer gets to be "chmod it" rather than "maintain a second symbol table".

- **WiFi power save, decided rather than inherited.** espix never calls
  `esp_wifi_set_ps()`, so it runs IDF's default of `WIFI_PS_MIN_MODEM`: the
  station sleeps and wakes to hear a beacon once per DTIM period. That is the
  right default for a sensor that speaks once a minute and the wrong one for a
  device you hold an SSH session to, because every exchange can wait on the next
  beacon -- typically 100-300ms depending on what the access point advertises.

  Not the PHY rate, which was the first guess: that is rate-adaptive already,
  and AMPDU is on in both directions with a 16-frame block-ack window. The sleep
  schedule is the part nobody chose.

  **Measured, and it is not the problem. 2026-09-08.** The dynamic hold below was
  built and instrumented -- `WIFI_PS_NONE` held from the first SSH session to the
  last, off the existing session refcount -- and it changed nothing that could be
  measured:

  | | power save default | held off while connected |
  |---|---|---|
  | login, total | ~3.5s | ~3.5s |
  | ...of which key exchange | 1037 ms | 1031 ms |
  | scp upload / download | 815 / 720 KB/s | 807 / 674 KB/s |
  | ssh stdin | 236 KB/s | 237 KB/s |
  | ping RTT, 3s gaps | 55.9 ms avg | 62.1 ms avg |

  The ping A/B is the direct test and needed care to get right: pinging every
  0.5s keeps the radio awake in *both* arms, so the first attempt compared
  nothing. Re-run with three-second gaps -- long enough to sleep between -- the
  two arms produce the same descending 89/54/21 ms sawtooth, which is the access
  point's behaviour and not the station's sleep schedule.

  So the 100-300ms beacon penalty reasoned about below is real in principle and
  absent on this link. The login was slow for an entirely different reason:
  **PBKDF2 cost 2030 ms of pure CPU**, against the "~100ms" its own comment
  claimed. That is now 223 ms, after `auth.c` stopped going through PSA — see
  [UPSTREAM.md](UPSTREAM.md#psas-pbkdf2-re-derives-the-hmac-key-on-every-iteration).

  Kept open rather than closed, because "no benefit here" is not "no benefit" --
  a different access point with a longer DTIM could still show it. But it is no
  longer a latency fix, and holding power save off costs energy for nothing, so
  it should not be adopted without measuring on the link in question.

  What made it look interesting is that neither answer is right all the time, so
  it wants to be dynamic: `WIFI_PS_NONE` while a session or transfer is live, and
  back to `MIN_MODEM` when the device is idle. espix already knows when that is
  -- the SSH server tracks its sessions and `espix_proc` its processes -- so the
  policy has somewhere to live, and the shape is the same one a laptop uses when
  it stops power-saving on the interface you are actually using.

  Worth measuring rather than assuming, and the measurement now exists: the same
  `testapp out 5000` run over WiFi and over USB-NCM, where USB is the control
  because it has no radio and no sleep schedule. 347 lines/s against 389 today.

- **WiFi roaming and multiple networks.** One SSID, one AP, no BSSID
  reselection.
- **A floor under the clock before NTP answers.** On a cold boot espix reads
  1970 until SNTP replies, deliberately: an obviously wrong date cannot be
  mistaken for a real one, it costs no flash writes on a filesystem that pays a
  block erase per write, and there is no persisted state to go stale. A soft
  `reboot` keeps the clock — ESP-IDF holds the offset in an RTC retention
  register, verified by setting 2035, removing `/etc/wifi.conf` so nothing could
  re-sync, rebooting, and finding 2035 intact — so this is a cold-boot-only
  window, about 6.5 seconds with a working network.

  What makes it worth revisiting is *what* falls in that window. Everything
  espix writes for itself does, structurally: those files are written during
  boot, and boot is when the clock is wrong. On a fresh device `/etc/passwd`
  (2.9s), `/etc/ssh/host_ecdsa_key` (3.4s), `/etc/hostname` and
  `/etc/wifi.conf` are all created before the sync at 6.5s, and keep 1970
  mtimes for good.

  Three consequences, in increasing order of how much they will hurt. Time runs
  backwards across a power cycle, so a file written before it is dated 2026 and
  one written seconds after is dated 1970 — anything comparing mtimes (rsync,
  an sftp client syncing a directory, "newest wins") is silently wrong. A device
  with no network never gets a clock at all. And TLS is the forcing function:
  certificate validity is checked against the clock, so HTTPS, OTA and MQTT all
  fail at 1970, and the workaround people reach for is disabling validation,
  which is worse than a wrong clock.

  The argument for 1970 assumes the clock *value* is the signal that time is
  unverified. It is not — `espix_time_is_synced()` is, and it stays false
  whatever the clock reads. So a floor costs no honesty: it buys plausible file
  timestamps *and* keeps an accurate "not confirmed this boot", which is the
  split systemd already makes between `TimeEpoch` and timesyncd's state.

  The fix, when it is done: floor the clock at the later of the firmware build
  epoch (baked in by CMake, no writes at all) and a timestamp written when NTP
  confirms and on `reboot` — roughly one write per boot, against the hourly cron
  `fake-hwclock` uses on Raspberry Pi. Never move the clock backwards, and leave
  `espix_time_is_synced()` meaning exactly what it means now.

  Note while doing it that espix cites Raspberry Pi as precedent for having no
  RTC, which is true and reads as support for the current behaviour — but RPi OS
  runs `fake-hwclock` and does not sit at the epoch. The comparison argues the
  other way.

  **NFS is already a user of this, from outside the device.** A client asks for
  a file's times and prints whatever the volume holds, so a stick written before
  the first NTP sync reads 1970 on a machine whose own clock is perfectly good --
  and the client cannot correct it, because the timestamp is the server's to
  keep. `SETATTR` lets a client set a time it knows, but not the time a local
  write should have; only a floored clock does that. Nothing else in the
  ROADMAP's clock item has a user waiting on it, which is the argument for doing
  it sooner rather than when the RTC work happens.

- **An NFS handle table that does not pay a path per handle.** A handle names a
  slot in a table of paths, because 28 bytes cannot hold a path and a path is not
  what stays still when a directory is renamed -- [NFS.md](NFS.md) has the shape.
  Each slot is a fixed 256 bytes, the longest path espix allows anywhere, so 1024
  slots is 264 KB of PSRAM and the paths on a stick are 30 bytes. The table is
  now given back when the last client unmounts, so the idle cost is zero; the
  *mounted* cost is still a path's worst case multiplied by a directory's worth
  of entries.

  Keeping the paths in one pool and the slots as (offset, length) is eight bytes
  rather than 258: an 8 KB index and a 64 KB pool holding about two thousand short
  paths, so ~72 KB for more capacity than today. What makes it more than a
  rewrite is eviction, and it has to be decided rather than discovered: a path
  overwritten while a client still holds its handle resolves to the *wrong* file,
  which is worse than failing. Either the pool is never reclaimed until the table
  is released -- a full pool then means what a full table means today -- or the
  oldest slot goes first and the client recovers from `NFS3ERR_BADHANDLE` as it
  already does. Worth measuring which of the two a real stick reaches first.


- **NFSv4.** The version a client asks for first, and every distribution's
  `mount.nfs` tries it before being told `vers=3`. It is a different protocol
  rather than a later revision: COMPOUND, a pseudo-filesystem to walk, state and
  leases, a delegation model, and its own id-mapping. Weeks, not hours, and the
  reason to do it is that "mount it with no options at all" then means no
  options on any client -- worth knowing it is a project, not a patch.

- **Advisory locking, which is currently a lie told politely.** statd answers
  SM_MON so that a client will mount, and nothing arbitrates: two clients
  locking the same file both succeed and neither is told. What it costs is the
  NLM protocol -- LOCK, TEST, UNLOCK, the GRANTED callbacks, and a state table
  that has to survive a client vanishing -- plus the decision of what a lock
  means when the lock holder is the board and the file is on a stick somebody
  can pull. It buys correctness for the case the NAS is for: two people writing
  the same directory.

- **More than one request at a time.** The daemon serves one RPC per loop, so a
  slow directory scan is every other client's latency. A second worker task
  would need the handle table and the export table to be safe under concurrency,
  which they are not today -- they are single-threaded by construction and say
  so. Moderate, and only worth it when there are several busy clients.


- **SMB: macOS writes `._` files.** Finder keeps extended attributes and
  resource forks in AppleDouble `._name` files on a server that does not
  advertise named streams, so browsing from a Mac writes `._*` beside the files
  it touches and keeps re-reading them (the churn in smbd's DEBUG log). Samba's
  vfs_fruit answers with streams instead; smbd would need named-stream support
  (`::$DATA` plus the `AFP_AfpInfo` and `AFP_Resource` streams) to do the same.

- **SMB: what smbd still answers loosely.** CHANGE_NOTIFY is refused, so
  Explorer and Finder poll a folder instead of being told it changed. LOCK is
  granted without a lock manager. Security queries get an empty descriptor:
  espix's owners and permission bits are not mapped onto NT ACLs, so every
  client sees full access and the VFS decides. One share, one user, and SMB
  3.0.2 at most (3.1.1 would need preauth-integrity signing and breaks guests).

## Audio

Phase 1 (Bluetooth speaker playback) is built; [AUDIO.md](AUDIO.md) has what it
is and what it is not. These are the things it needs next, roughly in the order
they block.

- **A source layer with read-ahead, above the filesystem.** The engine reads PCM
  with `read()` into a 32 kB chunk it owns in PSRAM, which is correct but
  blocking: the decoder waits on the filesystem, and the filesystem is slow
  enough that a 44.1 kHz stereo WAV sits right at the edge (~880-960 ms of read
  per second of audio on USB, ~1050 ms on littlefs, which underruns). A small
  double buffer, or a prefetch task, reading 32-64 kB ahead of the decoder,
  hides that latency instead of exposing it. It is also the one place a file and
  a URL source should share: an HTTP source needs the buffering more, and the
  decoder should not know which it is talking to. This is the page-cache and
  readahead analog, and it is the architectural fix rather than a bigger read.

  What it is not: a general page cache. It holds one stream ahead of the
  decoder, for as long as the stream is open, and frees it after.

- **Chunk to the medium.** Reads should be a multiple of the filesystem's block,
  and for USB the mass-storage transfer size should be big enough to amortize
  the BOT overhead. The engine's 32 kB is a fixed number today; per-medium (and,
  for USB, per-transfer) sizing is the small version of this.

- **littlefs tuning.** Larger cache and read sizes, and never run the volume
  near-full -- littlefs degrades when it is. Held back deliberately: the cache
  is internal RAM, the scarce pool, so this waits for the memory work below
  rather than taking another kilobyte today.

- **Negotiate the sink's rate before resampling.** The ASRC now covers a
  mismatch (`esp_asrc`, hardware on the S31), but conversion is the fallback.
  When the source is known before the link is opened, and the sink advertises
  the source's rate in its codec capabilities, ask for it in the preferred
  codec config and pass the PCM through untouched. That is free and is the
  common case -- the Q45 advertises every SBC sample rate -- so it is the path
  the ASRC should not be needed for.

- **The codec and quality choice should be our policy over the library's API.**
  `esp_a2d_source_set_pref_mcc()` is the right call and is in use, but its values
  are hardcoded (mono, bitpool <= 35). They should be *computed*: intersect what
  espix can encode with what the sink advertises -- rates, channel modes,
  subbands, block length, allocation, bitpool range -- take the best of the
  intersection, then de-rate to what the link has been *measured* to hold.
  Today's mono/35 is the measured point, not the capability: the sink advertises
  joint stereo and bitpool 52 and the link cannot hold it. Keeping capability and
  measured-reliable separate is what lets testing raise it later.

- **Internal RAM is what blocked MP3, not the decoder.** Measured: with the
  chunk buffers in PSRAM the MP3 decoder is ~11% of a core and the ring stays
  full; the earlier "~2900 ms per second" was the decoder spilling to PSRAM
  after Bluetooth had fragmented internal. The fix was the buffer placement, not
  a faster decoder -- see AUDIO.md.

## Memory

Internal RAM is the scarce pool (about 296 kB, and Bluetooth Classic takes a
large share of it). PSRAM is 13 MB and nearly free. Most of the work so far has
been moving things off internal by hand -- GMF's allocator preference, this
engine's buffers, the PCM ring's storage -- and hand-tuning does not scale. It is
also how a subsystem ends up with no headroom for the one allocation that
matters.

- **Budgets before a reaper.** The simple, predictable version is a static cap
  per subsystem (cache bytes, stream bytes, task stacks), enforced at the
  allocation site. An MCU has no swap and no MMU to make overcommit safe, so the
  failure mode to design for is not "slow", it is "this allocation must not
  fail". Budgets give that, and they make the next idea safe by marking which
  memory is cache and may be lost.

- **A reclaimable-cache registry, then a reaper.** The idea worth keeping from
  the sketch: let caches register themselves -- a size, a priority, and an
  eviction callback -- so that when an allocation that *must* succeed would fail,
  the allocator can evict the least important cache and retry, disk/VFS cache
  first, oldest first. Two rules make it trustworthy rather than clever: only
  *registered caches* are evictable (never task stacks, DMA buffers, live
  streams, or anything with a pointer out), and eviction is the cache's own
  code, so it cannot break its invariants. Under those rules "keep little free
  memory and reclaim on demand" is safe -- but only for the pools it is allowed
  to touch. In practice that means PSRAM: internal RAM should stay budgeted,
  because reclaiming internal while a Bluetooth allocation waits is exactly the
  failure the reaper is meant to prevent.

  It pairs with the fault reaper in Processes: both free what a dead task held.
  And it is a policy layer, not isolation -- without an MMU it
  cannot reclaim memory an app has already corrupted, only memory a cache has
  declared expendable. The MMU/isolation work is what would turn it into a
  safety mechanism rather than a convenience.

  Not small, and not urgent while `play` holds one stream and the caches are
  small. Worth writing the registration interface early, so caches are born able
  to be evicted instead of retrofitted.

- **An S3 app's `realloc` of an escaped block.** When no arena region can hold a
  request, the block comes from the global heap and is recorded, so exit frees
  it (`abi_alloc.c`). `realloc` of one goes to `heap_caps_realloc`, which may move
  it while the record keeps the old pointer, and exit then frees memory that is
  no longer the app's. Not yet seen on a board; the fix is to update the record
  when the block moves.

- **S3 app stacks sized by measurement.** An app's stack is what it links for
  (`-z stack-size`) or 16 KB, and one that needs less still gets 16 KB, because
  every syscall's kernel frames share it and their depth is unmeasured. Measured,
  that depth would let a small app ask for less, as Linux takes the size given.
  Doom's 256 KB is carried over rather than measured.

- **VNC keeps a descriptor for the boot.** Its wake eventfd (`rfb.c`,
  `wake_open()`) is made by the first `vnc start` and never closed, so it holds
  one of the S31's 16 free descriptors after `vnc stop`, and a `-j4` test run
  after that sees ENFILE: why 63-desktop-term runs with the app suites. Closing
  it at stop needs the damage hook (`rfb_damage_hook()`, set once and never
  removed) and the close ordered under one lock.

- **Swap, for U-mode apps on the S31.** Once apps run in their own address
  spaces with refcounted frames ([USER-MODE.md](USER-MODE.md)), an anonymous page
  can be written out and its PTE cleared; the next touch faults and reads it back
  into whatever frame is free. Three things it needs:
  - **A way to see which pages are in use.** The S31 leaves the PTE's A bit to
    software (the spike found it faults instead of being set), so clearing A on a
    page and counting the faults that follow is the access sampling a clock
    algorithm wants. It costs a fault per sampled page.
  - **A swap device that is fast enough.** A file or partition on USB storage or
    an SD card, not the internal flash, which wears. A page-in is a 4 KiB read
    on a fault path, so the fs and USB mass-storage throughput and latency are
    the limit; they need measuring and probably work first.
  - **A policy for what never swaps:** kernel memory, page tables, DMA buffers,
    and pages an app has locked.

  WORKLIST R-P7.5 recorded the earlier view that swap needs an MMU and would be
  slow; the first half is now answered, the second is the work above.

## A game as the showcase app

Attempted, and stopped at the memory wall. The target was **Quake 2** — the port
that already exists for the ESP32-P4 (`alexkid77/ESP32_QUAKE2`, the
`quake2generic` engine with its `ref_soft` software renderer) — packaged as an
espix app, launched from a desktop icon, taking the screen and giving it back.
It is the workload the whole loader/export-table/app-ABI stack exists for: a real
program that names only the ABI, with nothing added to the kernel for it.

**It builds, loads and runs up to the map.** The engine reads
`baseq2/pak0.pak` (1106 files), initialises its console, loads `ref_soft` at
320x240, runs `InitGame`, and starts the demo map:

```
====== Quake2 Initialized ======
FS_BIG: maps/demo2.bsp (2102792 bytes)
Error: Hunk_Alloc overflow
```

**The wall is PSRAM, not code.** The P4 port was tuned for 24 MB; this board has
16 MB (about 13.5 MB usable, shared with the firmware). The demo needs roughly:
map statics ~2.8 MB, other engine statics ~2.9 MB, hunk pool 5-6 MB (the P4 port
used 7 MB), zone + surface cache + images 2-3 MB, app text/data/image/stack
~1.6 MB, canvas 0.15-0.5 MB — about 15-16.5 MB. That is *after* quartering the
map limits, carving the hunk out of the arena, and cutting the surface cache and
the canvas; it does not close.

**Outlook.** A board with 24 MB of PSRAM should run this as-is. On 16 MB it needs
the engine's permanent statics moved into the hunk, where stock Quake 2 keeps
them, so the map arrays share the level pool instead of occupying `.bss` for the
system's lifetime. That is the one structural change that would close the gap,
and it is engine work rather than espix work — which is why it is parked here.

**Cheaper first steps, in order:**

- **PIE `memcpy`/memset`.** The P4 port's SIMD routines assemble for the S31's
  `xespv` extension unchanged, but S31 PIE is core-1-only, so the routines (and
  the tasks that call them) must be pinned there. Worth benchmarking on the S31
  before adopting.

## App data the program does not ship

A program's data is not the kernel's business, and the shape is the one real
systems use: the program declares what it needs in `apps/<name>/appdata.conf`
(`data <url> <path> sha256:<hex>`), and the launcher fetches it before spawning.
That is built -- `espix_net_fetch()` does the transfer, `espix_appdata_ensure()`
reads the manifest, the desktop and the shell both call it with their own
reporter, and the fetch runs on a task of its own so a download does not stop
the RFB encoder.

What remains is the progress UI: it is a bar rather than a cancel, so there is
no way to stop a first launch short of killing it.

## The desktop, further

The desktop is LVGL on espix's compositor, with its apps built in
([DISPLAY.md](DISPLAY.md#the-desktop)). What would come next, roughly in the
order of what each unlocks:

- **LVGL for apps that are not built in.** A program on the filesystem cannot
  draw with the kernel's LVGL: it gets a surface through `espix_gfx` and draws
  pixels. The kernel's LVGL is the desktop's, configured for what the desktop
  uses (its widgets, its fonts, RGB565) and free to shrink with it, so it is no
  ABI to offer apps -- and an S31 app runs in U-mode and could not call it
  anyway. Apps carry their own LVGL, then share one:
  - **A template a fresh SquareLine or LVGL Editor export drops into.** A
    third-party export runs: `apps/c3mini`, fbiego/esp32-c3-mini built from
    source unchanged (LVGL 9.3's API on 9.6), its SDL2 board layer ported to
    `lv_espix` in ~300 lines; 2.8 MB with four of its hundred faces, on the
    S31. What is left is a template that takes an export with no board layer
    of its own, and a run on the S3, whose PSRAM a 2.8 MB app may not fit.
  - **A shared `libLVGL.so`:** a full LVGL build of its own, not the desktop's,
    loaded with its first app and dropped after its last as `libc.so` is. Each
    app keeps its own state: with `LV_ENABLE_GLOBAL_CUSTOM` all of it is one
    `lv_global_t`, per process. The template chooses between bundling LVGL and
    linking the shared one. On the S31 it is a fixed-address image of pure code,
    as `libc.so` is, until shared objects there bind by name (the app ABI,
    above).
- **Hardware help for an app's LVGL, once measured.** An app's LVGL draws in
  software into a kernel surface, as the desktop's mostly does: the desktop's
  one hardware unit is the S31's PPA for opaque fills of 64k pixels or more
  (`components/espix_lvgl/draw_ppa.c`), and the S3 has no PPA. What
  `lv_demo_benchmark` as an app shows is what decides these (`lvgl-demo
  benchmark`). At 800x600, all scenes averaged:
  the S31 36 FPS, 22 ms to render and 5 to present; the S3 27 FPS, 46 ms to
  render and none to present, since it draws in the canvas itself.
  - **The S31's present is a copy:** a full-screen U-mode app draws into a
    surface of its own, which present copies into the canvas -- 18 ms for a
    whole 1280x720 frame. Mapping the canvas into the app while it owns the
    screen would save it, against the encoder then reading what the app is
    drawing. A window is the same: the app's surface and the kernel's buffer
    are two of the content's size, 600 KB of a 480x320 window's 630, and
    lending the kernel's buffer would keep one.
  - **The kernel's LVGL at `-O2`.** The firmware is built at IDF's debug level
    (`-Og`), LVGL with it; an app's LVGL is `-O2`. One component's level is a
    cheap lever to measure on the desktop's own drawing.
  - **Offloading to the kernel.** A draw unit in the app's LVGL whose dispatch
    is a syscall on its surface, which the kernel runs on the PPA (S31) under
    the same threshold as the desktop's fills; batched, so a syscall's
    microseconds are paid once for several operations. Fills first; blending
    or scaling the app's own images later, since the kernel must then reach the
    source pixels in the app's memory and keep the caches coherent. The arbiter
    is re-evaluated then: how many requests it takes in flight, whether the
    engine runs queued jobs back to back, and fairness between the desktop and
    apps.
  - **JPEG for apps:** an LVGL image decoder in the app that calls the kernel's
    `espix_image_jpeg` -- the codec on the S31, TJpgDec on the S3 -- which the
    desktop's photo viewer already uses.
  - **SIMD for software drawing,** the kernel's LVGL and apps' alike. On the S3,
    esp_lvgl_port's PIE routines (a fill and an RGB565 blend into RGB565;
    Apache-2.0) through `LV_DRAW_SW_ASM_CUSTOM`, without the rest of
    esp_lvgl_port, which is built around an `esp_lcd` panel. On the S31 the same
    two written for its PIE, which only core 1 has: the draw thread pinned
    there takes them and the one on core 0 keeps C; a U-mode app also needs PIE
    enabled in U-mode and its registers saved per task. esp_lvgl_port has no
    RISC-V versions to start from; esp-dsp's ESP32-P4 code is the closest.
  - **Draw threads pinned to separate cores,** if a benchmark says it pays.
    LVGL starts its two unpinned (`xTaskCreate` in the kernel, `pthread_create`
    in an app), and IDF pins a task to the core it first uses the FPU on, so
    both can end up on one -- as `lvgl-demo`'s two did on the S31. Pinning needs LVGL's thread layer
    (`LV_OS_CUSTOM`) and, for apps, `pthread_attr_setaffinity_np` in libespix.
- **The rest of the window API.** An app has a window
  (`espix_gfx_open_window()`, apps/README): a buffer the size of its content,
  damage on present, pointer and keys while it has them, a size the user sets
  and a resize event, a close request -- the Wayland model, since this
  compositor already owns every pixel. What it lacks:
  - **More of the desktop-entry format** (apps/README): an `Icon=` that is an
    image file, not only a built-in name; `Categories` as submenus of
    Applications, which scrolls past its 24 entries; `Path=`; and an app
    started from the desktop running as the desktop's user, esp, where it now
    runs as root.
  - **A full-screen app beside a sleeping desktop.** `X-Espix-StopDesktop`
    stops the desktop for an app that needs its PSRAM, and stopping closes
    every window, the apps' with them (they get CLOSE). The desktop could
    instead keep running and free what is big -- the windows' and the shell's
    surfaces, LVGL's draw buffers -- while keeping its state: the windows,
    their places and order, the apps' windows and the terminals' sessions and
    screens. The apps in windows go on drawing into their own buffers, unseen,
    and the desktop draws it all again when the full-screen app gives the
    screen back.
  - A Wayland compatibility layer, the wire protocol for real clients, only
    once a real client wants one.
- **SDL2, then raylib and TinyGL or PortableGL, on that API.** SDL2's video
  backend is a window, a framebuffer and events; raylib and the software GL
  rasterisers sit on SDL or on a framebuffer. Each is a port of a library, not
  kernel work.
- **SquareLine Studio and the LVGL Editor**: a template whose output builds as
  an espix app, once apps can use LVGL.
- **The music player, on LVGL's music demo.** `lv_demo_music`, which Espressif's
  LCD examples show off, is a finished player: spectrum, track list, transport.
  The player now is a title, a state, a volume slider and Stop. The demo's fixed
  track list becomes the file it was opened with (or its directory), its
  spectrum is fed from the audio pipeline, and its images and fonts cost flash
  to be weighed against the 4.1 MB kernel gate.
- **RGB888.** The canvas and every surface are RGB565. Desktop code takes pixel
  sizes from the surface rather than assuming two bytes, so a second format is a
  format field on the surface and the canvas, LVGL's RGB888 drawing turned on
  (`CONFIG_LV_DRAW_SW_SUPPORT_RGB888`, off now for flash), and the RFB
  conversion. Each surface costs half as much again.
- **A light theme and a wallpaper.** The palette is one table in `theme.c`. A
  wallpaper needs a background surface, 960 KB at 800x600, which the solid
  colour avoids.
- **A clipboard.** RFB carries cut text both ways -- the server reads a
  viewer's `ClientCutText` and drops it -- and LVGL's text areas would take it.
- **The cursor as a pseudo-encoding.** RFB's Cursor pseudo-encoding gives the
  viewer the sprite once and lets it draw it: no cursor pixels per move, and no
  fix-up after a CopyRect.
- **Notifications**, in the popup band above windows, for a finished download
  or a paired device.
- **Load the desktop when it starts, not at boot.** Both chips run their image
  from PSRAM, so the desktop's ~290 KB (LVGL, its fonts and the desktop;
  libvterm stays, for the console) is spent whether it runs or not. Code that is
  not resident comes from a file, as `libc.so` does: LVGL and the desktop built
  as a kernel module on the rootfs (and so on a USB disk, once the rootfs can
  be one), loaded into PSRAM by `desktop start`, bound by name to what the
  kernel exports, and tagged with the kernel's build ID so a stale file is
  refused rather than misbound; the last user's end frees it. No partition and
  no second image per OTA slot: it ships with the apps. What it costs against
  linking it in: an export table for what the desktop calls (the compositor,
  input, the terminal session, the allocator), and nothing of the module's
  still registered -- a timer, an interrupt, a callback -- when it goes.
  Running it from flash instead would cost no PSRAM but bring back the write
  stall XIP from PSRAM exists to avoid. Fonts can go first and alone, as LVGL
  binary fonts (`lv_binfont_create()`) on the rootfs, read in with the first
  window that names one.
- **App data at install time.** The first launch of plasma or doom fetches its
  data (see above); a package manager would fetch at install, and the desktop
  would list what is installed rather than a fixed pair.

## Moving pixels faster

Where the time goes, measured with `lvgl-demo` at 800x600 over TigerVNC on the
S3: LVGL renders a frame in 41 ms on average in a band, a whole-frame copy
between two PSRAM buffers costs 16-20 ms (the encoder's staging copy, an app's
band), and ZRLE encodes a full update in about 90 ms, so a viewer of the
Analytics gauges gets 8.5 updates a second. The S31 renders in 22 ms, copies
through the PPA and runs its PSRAM at 250 MHz rather than 80. Already recorded
elsewhere: the encoder's own levers (DISPLAY.md, "What the encoder costs" --
unchanged bands, both cores for the tile grid) and LVGL's (above, "Hardware
help for an app's LVGL"). Each of these is an experiment for a number, not a
decision. The first three are what Bevel OS, a desktop on an S3 driving VGA from
a PSRAM framebuffer, does about the same bandwidth
([its write-up](https://betterstack.com/community/guides/ai/bevel-os-esp32-desktop/));
our scan-out is the encoder reading the canvas, not a display:

- **Encode behind the compositor, not from a copy.** Bevel writes a region only
  behind the line the display has already read, which keeps a frame from
  tearing without a second framebuffer -- and its copies there ran 6.9 ms to
  0.55, the rows still in the cache. The encoder copies the whole canvas into a
  960 KB stage (16-20 ms on the S3) so the compositor may write while it
  encodes. Encoding straight from the canvas a band at a time, the compositor
  holding off the band being read (or writing it and marking it damaged
  again), would drop both the copy and the buffer: the largest single win on
  the S3, in time and in PSRAM, and cheaper than "flip, don't copy" below.
  What it must keep: an update's damage, its move and its pixels are one
  snapshot. Drawing mid-encode is harmless (its damage goes next time), but a
  canvas move mid-encode is not -- the next CopyRect would copy pixels the
  viewer was sent from after the move. So a move waits for the read to end, or
  becomes damage while one is in flight; the desktop's drag can defer to its
  next tick instead. The sink must never send while the canvas is held, and an
  S3 app drawing in the canvas then shares rows with the encoder, not a copy:
  measured on the S3 against today's parallel copy, since the S31's copy is
  the PPA's.
- **The pointer drawn on the way out.** The cursor is save-under in the canvas:
  every move writes the canvas twice, damages two boxes, and every copy is
  fixed up around it. Drawn into what the encoder sends instead, a move
  rewrites nothing; the Cursor pseudo-encoding (The desktop, further) then lets
  the viewer draw it, and for a panel backend it is drawn into the scan-out's
  bounce buffers, as Bevel does.
- **Damage composed in internal RAM, PSRAM written once.** Each layer's blit is
  a PSRAM read and write, and where windows overlap a canvas pixel is written
  once per layer. Composing a damaged region in an internal-RAM strip and
  copying it out once is Bevel's way; the strip comes out of the ~110 KB the S3
  has free, so `desktop bench` and `redraw` decide whether it pays.

- **The S3's memory system: what is left.** 64-byte data-cache lines and a 32 KB
  instruction cache are its defaults now (`sdkconfig.defaults.esp32s3`, with
  the numbers); a 64 KB data cache would cost the 32 KB of internal RAM the
  S3 does not have. Octal PSRAM at 120 MHz needs the flash at 120 MHz too --
  IDF has timing tables only for both on its 240 MHz core clock -- and is
  experimental and temperature-sensitive, so it is a board's choice, never a
  default; not on the board here, whose flash already loses bits at 80. The
  S31's caches are fixed and its PSRAM already at its top speed.
- **Copies by DMA, not the CPU, on the S3.** The S31's staging copy is the
  PPA's; the S3's is a `memcpy`. The S3's GDMA (`esp_async_memcpy`, which takes
  PSRAM) could do it, and an LVGL app's band: drawing in a band rather than the
  canvas gave a viewer 6.3 updates a second rather than 4.3, but cost LVGL 22
  ms a frame of copying, 28 frames a second down to 19.
- **Flip, don't copy.** A canvas of two buffers: the owner draws in the back one
  and present swaps them, as DRM's page flip does, and the encoder reads the
  front one with neither a staging copy nor a wait on the lock. One frame of
  PSRAM more (940 KB at 800x600): easy on the S31, dear on the S3. A cheaper
  half-way is a generation count: encode from the canvas itself and resend
  what changed under it.
- **Frame callbacks: what they buy on the S3.** An app is told when what it
  presented has been taken (`ESPIX_INPUT_FRAME`, apps/README) and the LVGL
  driver keeps one frame ahead of that. On the S31 it measured even -- LVGL
  renders fast there and the encoder is the limit -- so the number that
  decides it is the S3's, where renderer and encoder share two cores; with it,
  the encoder on one core and LVGL's drawing on the other. Waiting for each
  frame to be taken before drawing the next, with none ahead, cost a window a
  quarter of its updates: the frame came a render late for the viewer's next
  request.
- **Encoding chosen by its cost, not the client's order.** The wire is 1-3 ms
  an update on a LAN and ZRLE's encode 120-200, its zlib already at level 1, so
  on the S3 the cheaper hextile may deliver more frames even when a client lists
  ZRLE first; RFB lets the server pick any encoding the client offers.
  Similarly the pixel format: the server offers 16 bpp, and a viewer that takes
  it (TigerVNC asks for 32) saves the conversion and half the bytes.
- **The kernel's hot loops at `-O2`, and in IRAM where it pays.** Only the
  encoder's files are `-O2` today. On the S3 the canvas operations, the
  compositor and LVGL run `-Og` from PSRAM through the 16 KB instruction cache;
  on the S31, count cache fills before moving anything, since it is
  instruction-bound.

## Further out

Not costed, not committed to, and further from the current shape of espix than
anything above. Kept because they are why the project has the targets it has --
the P4's display and the S31's MMU are on the hardware list for these, not the
other way round.

- **Terminal output to a display**, and input from a USB keyboard and mouse. The
  first is the interesting half: a framebuffer console is a second transport
  beside UART and SSH, and the session layer was built transport-agnostic
  precisely so a third one could be added without touching the shell. The P4 is
  the target -- MIPI DSI, with an HDMI variant.

  The keyboard half has somewhere to land now: USB host mode already enumerates
  devices and identifies them ([USB-HOST.md](USB-HOST.md)), so what it needs is a
  HID class driver beside the mass-storage one, not a second stack or a second
  role.

- **Arduino sketches and ESP-IDF examples, as apps.** Both platforms have an
  audience espix does not, and neither needs a new execution model to serve them:
  an app is a cross-compiled ELF, so a sketch can simply *be* one. There is a
  working experiment — `apps/neopixel`, a 112-line sketch beside a shim
  (`main/espix_sketch.{h,cpp}` and `ctors.ld`) that supplies the `main()` espix
  calls, runs the global constructors the loader does not, makes Arduino's
  `delay()` a cancellation point through `--wrap`, and runs a named `teardown()`
  when a signal or Ctrl-C stops the app. Arduino is a dependency of *that app* and
  not of espix: the firmware stays Arduino-free, and that boundary is the thing to
  keep.

  **The direction is an Arduino layer on POSIX.** Every other app is now a POSIX
  program built by `espix-cc`; neopixel is the one IDF project left, on IDF's
  drivers through the kernel's tables. An Arduino runtime written over the POSIX
  calls espix supports (and its device interfaces as they grow) would make a sketch
  an ordinary POSIX app on both chips.

  **The cost worth attacking is that every sketch carries its own copy of the
  runtime.** `elf_loader` ships a dynamic-module API — `dlmod_relocate`,
  `dlmod_insert`, `dlmod_getaddr`, `dlmod_listname` — which espix uses none of.
  espix's resolver leaves loaded modules out of app lookup, so a shared runtime
  would be bound on purpose, the way `/lib/libc.so` is: that is the
  "Arduino as a runtime environment" idea. The gate is memory
  rather than API. The loader relocates a module into RAM exactly as it does an
  app, so a shared runtime would pin its resident size for the system's lifetime,
  where today it is paid per run and freed at exit. That has to be measured on a
  real sketch before anything is built on it — neopixel's ELF is 20 KB, most of it
  the Arduino core — and if it does not pay, the per-app copy is what already
  works.

  **How an app says it wants a runtime should not be a guess.** espix has no
  business sniffing a binary for `setup`/`loop`, or a name for `.ino`: the same
  mechanism has to serve IDF apps and plain POSIX ones, and a heuristic would be
  wrong in exactly the cases that matter. Two honest mechanisms, and they compose:
  *declare* it, the way an ELF declares its dependencies, so the loader loads the
  runtime before the app; or *reference* it, and let the miss trigger the load —
  the resolver hook already takes a symbol name and returns an address, so
  on-demand is a few lines inside something espix owns. Either way
  `Serial.println()` stops being `printf` with a comment explaining why, and
  becomes a global object the runtime provides, writing to the app's stdout, with
  `available()`/`read()` reading its stdin.

  **The Arduino IDE is a packaging job, and a pleasant one.** A board package is
  `boards.txt` plus `platform.txt`, and the upload step may be any tool — so
  "flash" becomes build, `scp` the ELF into `/bin`, add a unit, restart. That is
  the deployment espix already has, and the unit is what makes a deployed sketch
  outlive the login that started it. Two things to settle first: whether the sketch is built by the
  Arduino toolchain or by espix's, and how a target address is entered at all,
  the IDE's upload port being a serial idea.

  **ESP-IDF examples are a smaller audience and a larger surface**, and the reason
  is worth stating plainly: Arduino is a self-contained C++ core with one library
  pattern, while an IDF example assumes `app_main`, FreeRTOS tasks, NVS and
  stateful drivers. A symbol table can satisfy a stateless call and nothing else —
  `esp_timer` and `gpio` already are — so the honest staging is POSIX-shaped IDF
  calls first, which the ABI work above makes cheap, and the IDF application model
  not at all until something actually needs it.

These arrived with the project and predate almost everything in this file; they
are recorded here rather than in a separate note so there is one place to look.

## The arena's sizing, derived rather than estimated

 sizes a region from an estimate of the heap's own bookkeeping and then
verifies the fit, growing the carve by whatever it was short when the estimate
missed. That is correct, but it is a measurement made one request at a time. The
bookkeeping is a function of the pool size, so it could be measured once: sweep
allocation sizes up to the board's maximum, record where a fresh region falls
short and by how much, and derive the formula from that. A region would then be
the right size the first time on every target, with the verify loop kept as an
assertion rather than as the mechanism.

## Terminals

Both of espix's terminals are libvterm -- the desktop's window drawn by LVGL, the
on-screen console in Terminus 8x16 straight into the canvas -- set up the same
way by `espix_vt`, with libvterm's screen patched to scroll as a ring
(DISPLAY.md: [the console](DISPLAY.md#the-on-screen-console),
[the terminal](DISPLAY.md#the-terminal)). What is left:

- **Send the two libvterm patches upstream** (`tools/libvterm-*.patch`): the
  ring is a plain speed-up with a test, the cell size a one-line knob. Each
  version they land in is a patch fewer to carry.
- **The S31's listing is still slower than the old desktop's**: 0.77 s for 500
  lines against 0.44 s. The S3 is now faster than it was (1.06 s against 1.97),
  so what is left on the S31 is not the scroll; measure where it goes
  (`tools/desktop-bench.py --listing` with `log terminal debug`) before
  guessing.
- **Scrollback on the console,** as the desktop's window has: libvterm's
  `sb_pushline` callback, a ring of cells, Shift+PgUp. Bounded by PSRAM on the S3.
- **An anti-aliased console font where LVGL is built:** the console could draw
  the desktop's DejaVu through LVGL's font data when `CONFIG_ESPIX_LVGL` is on,
  and keep Terminus when it is not.
