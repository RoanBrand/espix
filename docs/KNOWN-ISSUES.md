# espix known issues

What is wrong or missing today and will surprise you: open bugs first, then
limits that are understood. An entry leaves when it is fixed.
[ROADMAP.md](ROADMAP.md) has the work that would lift a limit,
[UPSTREAM.md](UPSTREAM.md) the defects that belong to ESP-IDF, and
[ARCHITECTURE.md](ARCHITECTURE.md#platform-rules) the platform rules behind many
of these.

**Open bugs**
- [Crashes and corruption](#crashes-and-corruption)
- [Hazards not yet seen](#hazards-not-yet-seen)
- [Leaks](#leaks)
- [Storage](#storage)
- [Display](#display)
- [Network and memory](#network-and-memory)
- [Tests](#tests)

**Limits**
- [Processes and signals](#processes-and-signals)
- [U-mode apps (S31)](#u-mode-apps-s31)
- [POSIX apps without an MMU (S3)](#posix-apps-without-an-mmu-s3)
- [Filesystem](#filesystem)
- [Users and permissions](#users-and-permissions)
- [Shell and console](#shell-and-console)
- [SSH](#ssh)
- [Networking and time](#networking-and-time)
- [Display and desktop](#display-and-desktop)
- [Updates and crash dumps](#updates-and-crash-dumps)
- [Untested](#untested)

# Open bugs

## Crashes and corruption

- **The S3 has crashed under the full suite's four workers.** Within about two
  minutes of `make test`; idle it stays up, one worker passes, and the S31 never
  does it. The faults land in different places -- a bad free in mbedtls' ECP
  during a key exchange, a store fault in a flash read, a double exception
  saving context to a PSRAM stack inside a littlefs read -- and
  `make PROFILE=heapdebug` finds no heap damage first. The lead: flash and PSRAM
  share one cache on the S3 and most espix stacks are PSRAM; moving them all to
  internal RAM (`CONFIG_ESPIX_INTERNAL_STACKS`) ran out of memory first. The
  full S3 run of 2026-12-13 (538 passed) did not hit it.

- **A CacheError in SSH's SHA DMA, rare and unexplained (S3).** `exccause 0x47`
  in `Cache_WriteBack_Addr`, from `ssh_packet_read` -> `psa_mac_update` ->
  `esp_sha_dma_process` -> `esp_cache_msync` over the connection's PSRAM receive
  buffer. XIP from PSRAM made it rare, but it recurred once with XIP on, so
  either something still turns the cache off or the cause was never a disabled
  cache. Which of the seven cache faults fired has never been captured: run
  `make test-panic`, which holds the UART.

- **The PSRAM heap's free list was found corrupt (S3).** A wild store:
  `tests/run.sh -j 2 --seed 36501` once aborted in about 120 s, repeatably, and
  on 2026-12-14 ran clean on main (538 passed); the cause was never found. One
  bad free that corrupts this heap has been found and fixed since: a vfork's
  child allocated from its own arena, and a parent freeing that memory, as hush
  does, freed it twice. The
  panic landed in whichever task was hot (lwIP, littlefs, mbedtls, FreeRTOS's
  counts), so a watchpoint had no stable target. Ruled out: stack overflow, a
  kill holding the arena lock, stream teardown, PSRAM stacks with the cache off,
  frees outside an arena, and the PSRAM/DMA cache-line spill. Don't arm
  `CONFIG_FREERTOS_WATCHPOINT_END_OF_STACK` while the ABI watchpoint is on: they
  share the two watchpoint registers.

- **Something once wrote past the process table (S3)**, disabling half the ABI
  resolver: apps failed with `undefined symbol: getenv` until a reboot. The word
  past the table is now the table's own guard, checked at every spawn and
  watched by a hardware watchpoint (`CONFIG_ESPIX_PROC_ABI_WATCHPOINT`, proven
  with `crash abi`), so the next stray write panics at the writer.

- **A connection's teardown faulted once deleting its reader thread (S31)**: a
  load fault at address 4 in `uxListRemove()`, from `espix_pthread_reap()`, as
  three connections closed in one millisecond under 32-umode and three loops of
  `ssh` execs. 252 connections under six loops did not repeat it.

- **A login under parallel load occasionally fails**: one in nine rounds of a
  session plus four connections at once. A login takes 4 s alone and 9-12 s
  with five at once, well inside its 25 s budget. Next: the serial console with
  `dmesg -n debug` during a parallel run.

- **The S31's 2D-DMA engine has wedged twice** (chip v0.0): a PPA SRM blit that
  never completed, and a JPEG decode spinning in `dma2d_hal_rx_reset_channel()`
  until the interrupt watchdog. Nothing reproduces it (`display ppatest`,
  `display dmatest`, `tools/vnc-soak.py`), and TRM v0.2's reset sequence waits
  for the channel's reset-available bit with no bound given. In place: one
  arbiter for every PPA and JPEG job (`espix_dma2d.h`), and a PPA job past
  250 ms sends the PPA's work to software until it completes (`display status`
  counts them). The JPEG reset spin is inside IDF and cannot be bounded. Both
  wedges (2026-10-15) came before espix's IDF had 1e90de680, which decides PPA
  idleness under the engine lock, the likeliest cause of the stuck blit; v6.1.1
  has it.

- **Once, the S3's network died under `lvgl-demo` and a TigerVNC viewer**, and
  later its serial console too, until an EN reset. Twelve minutes of scripted
  clicking did not repeat it. If it returns: `wifi`, `ip`, a ping, `free` and
  `ps` on the serial console, then `crash`.

- **The S3 board here loses bits in files** (a GOOUUU clone, Boya flash). About
  one 846 KB upload in six stores single bits flipped 0 to 1, and a file that
  read back right forty times later had two bits flipped, surviving a reboot.
  Not RAM (400 pattern passes clean) and not the flash clock (40 MHz as bad as
  80); marginal cells or supply under WiFi and flash writes fits. The S31 lost
  nothing. The same board once timed out an erase and refused write-enable until
  a reset; `/` goes read-only then. OTA checks every archive's SHA-256 for this.

- **The first boot after an EN-pin reset locks up (S31)**, as esptool's resets
  are: core 0 faults on its first instruction from flash
  (`esp_ocode_calib_init`, then the panic handler), the chip takes a
  `CPU_LOCKUP_RESET`, and the second boot runs normally. `uptime` then says
  "last reset: unknown". A power cycle and a panic's restart boot cleanly.

- **A panic restarts through a watchdog one time in six (S31)**: 4 of 25
  `crash` panics during USB writes came back as `other-wdt`, with Thread off.
  The board comes up either way.

## Hazards not yet seen

Defects the code allows, with nothing yet observed.

- **A process killed inside an allocation orphans the arena lock**
  (`s_region_lock`): the next taker walks the freed TCB for priority
  inheritance, the class the SSH locks were fixed for.
- **A process killed inside libc can leave a stdio lock held.**
  `proc_force_kill()` gives it `KILL_UNWIND_MS` to leave libc first, and one
  that stays is deleted anyway; a console app writes through the kernel's
  `stdout`, so its orphaned lock would stop every later writer. A task deleted
  inside lwIP's `send()` would leave its socket stuck the same way.
- **An S3 app killed while it holds the canvas lock orphans it**, leaving the
  canvas unlocked for the rest of the boot. SIGTERM ends an app between frames;
  a lock its dead holder's process can give back would end it.
- **Loading an app on the S31 could fault the cache**: elf_loader writes the
  cache back outside the flash lock
  ([UPSTREAM](UPSTREAM.md#the-s31s-flush-writes-back-the-cache-outside-the-lock-it-then-takes)).
  XIP from PSRAM keeps a flash write from disabling the cache.

## Leaks

- **About 28 heap blocks per run** in 40-transfer and 45-throughput. The sftp
  session measures clean, so their file writes and `sftp -b` are next.
- **An SSH session whose client vanishes leaks about 500 bytes of PSRAM** (+5 K
  and +9 blocks over ten `ssh -tt` clients killed); a logout leaks nothing.
  `profiles/heapdebug.conf` and `heaptasks` name the allocating task.
- **A force-killed process leaks its `funopen` streams**, about 2.5 KB a kill:
  closing them is the call that would block.
- **A hard kill skips an IDF app's `teardown()`**, so an RMT channel or a GPIO
  reservation outlives it (`GPIO 48 is not usable` on the next run). SIGTERM's
  grace runs it; SIGKILL, or a SIGTERM ignored past the grace, does not.
- **Each killed run of Doom on the S3 leaks about 5 KB of internal RAM**; a
  killed test app leaks nothing.
- **A U-mode thread still running 2 s after its process ends is deleted, and
  leaks its ~280-byte record in internal RAM** (`THREADS_GONE_MS` in
  `umode.c`). A SIGKILL's threads leave in time and leak nothing. Freeing the
  record from a FreeRTOS deletion callback made exiting processes hang on their
  address space's lock, in a test that forced every deletion; not understood.

## Storage

- **An S3 app that faults inside a filesystem call leaves littlefs locked**, and
  every later call into `/` waits. Reboot. The S31 checks an app's buffers first
  and answers EFAULT.
- **A read on the 3.1 TB Samsung T9 returns different bytes when repeated**,
  about one in sixteen, near the partition's start just after a mount, reported
  as success. GPT sectors are re-read until two agree; an exFAT directory scan
  can still stop early. The fix to try: on `EBADMSG` from exFAT's entry-set
  checksum, reopen the directory and scan again. A SanDisk Cruzer is clean on
  the same board; the T9 without its hub is untried. Not rechecked on IDF
  v6.1.1, which fixes the transfer size limit (341aaf12f).
- **A stick that keeps its power through a reset mid-write can stay dead until
  it is replugged**: the next boot does not enumerate it (`lsusb`: one device
  object, none enumerated). EN-pin resets on the S31 did it twice, then not in
  three tries; on the S3 behind a powered hub, one panic in four. Linux
  power-cycles the device's port. IDF can power only the root port, and cycling
  that left the stick dead behind a self-powered hub
  ([UPSTREAM](UPSTREAM.md#a-hubs-port-power-cannot-be-switched-from-outside-the-driver)).

## Display

- **A VNC viewer that dies without closing wedges the listener**: `vnc stop` and
  `vnc start` fail with `ESP_FAIL` until a reboot. The listener should notice
  the dead socket (a read of zero, a write error, or a heartbeat) and detach.
- **The bottom row of a PPA-scaled surface is noise** (Doom's 320x200 on its
  320x240 canvas): the scale reads or writes past its last row.
- **Doom cannot start twice in a row on the S3**: it sizes its zone as the
  largest free block in whole MiB, so the second run takes 3 MiB and leaves
  266 KB, too little for the VNC connection that follows.
- **A USB receiver powered up with the board sometimes fails to enumerate**
  (`CHECK_SHORT_DEV_DESC FAILED`) and nothing retries until it is replugged
  ([USB-HOST.md](USB-HOST.md#keyboard-and-mouse)). Not seen lately.
- **1280x720 video plays only fullscreen on a 1280x800 canvas**: in a window
  the encoder's 1.8 MB input buffer did not fit; whether dropping the VNC
  staging copy made room is not measured.

## Network and memory

- **Ethernet passes no traffic after a hard reset over USB-Serial/JTAG**
  (`esptool --after hard-reset`, which a coredump read does), though the link
  and the address come up. A soft `reboot` or an OTA is fine; a power cycle
  clears it.
- **Low internal RAM turns errors into the wrong ones (S31).** A full run at
  `-j 4` takes the internal heap from 115 KB to 27-31 KB. sshd then resets
  logins at key exchange, a spawn fails with ENOMEM, and once an `echo >>` was
  lost with no error (10-fs, seed 92866).
  [ROADMAP](ROADMAP.md#memory) has the per-session diet.

## Tests

- **65-flashstall's control is not reliable on the S31**: an erase measured
  31-38 ms against SSH round trips of about 40 ms after the full suite, and
  60 ms alone. It fails on main too.
- **`testapp vfork` once went silent after its child's fault** under load
  (30-proc, S31, `--seed 84799 -j 4`); alone it passes 15 of 15.

# Limits

## Processes and signals

- **A compute loop in an M-mode app never sees a signal.** Delivery is at the
  calls espix publishes -- the sleep family, `pause`, `select`, `poll`, a read of
  stdin -- and `espix_sigcheck()` is exported for a loop; SIGKILL is the answer
  for somebody else's binary. A U-mode app takes signals anywhere.
- **In an M-mode app, `exit()` from a thread it created ends only the thread**:
  the process's exit is a `longjmp` to the first task's frame. A U-mode app's
  `exit()` ends the process.
- **`kill` escalates even past SIG_IGN.** SIGTERM, a grace, then SIGKILL, where
  Unix would leave a process that ignores SIGTERM running.
- **`kill -9` lets an app run up to 250 ms to its exit**: espix asks first and
  deletes a process that has not left, so a killed `cat` still prints its
  count. One that never calls in ends with 137.
- **A fault in a kernel task reboots the board**, and is reported in `dmesg` on
  the next boot. An app's fault ends only the app, without undoing what an MMU
  would have prevented: an M-mode app's wild writes before it faulted, and a
  kernel lock held when it faulted inside a kernel call. A blown M-mode stack,
  and on Xtensa `__builtin_trap()`, still reboot.
- **`ps` keeps the last eight exits** (`ESPIX_PROC_DONE_MAX`).
- **App start-up costs about 300 ms** for a 25 KB app: the command lookup, the
  spawn and reading the image take about 80 ms each.
- **An SSH key exchange starves apps** for its ~200 ms of CPU: connections run at
  priority 4, apps at 3.
- **Descriptors are a system-wide budget.** IDF's table holds 128: 40 kept for
  sockets, the other 88 shared by every process's open files, pipe ends and
  terminals. Within that, 32 pipes, 96 open files (5 on a FAT volume), 32 open
  `/dev` and `/proc` files, and 32 descriptors a process. A build with the Thread
  border router keeps IDF's 64, 24 of them for files, because its library is
  prebuilt.
- **Resource limits are reported, not enforced**: `getrlimit` gives 32 open files,
  no core file and no limit on the rest; a lower limit `setrlimit` sets is kept
  for `getrlimit` and does nothing else.

## U-mode apps (S31)

An app built with `tools/espix-cc` runs in U-mode in an address space of its own
([USER-MODE.md](USER-MODE.md)). What it cannot do yet:

- **A real-time signal is not queued**: one sent again while it is pending
  arrives once, as the others do. There is no `sigwait` or `sigqueue`.
- **No robust or priority-inheriting mutexes.**
- **No process-shared mutexes or condition variables**: futexes are private to a
  process, so a waiter on memory a `fork()` shares is never woken from the other
  side. There is no `shm_open`.
- **A `fork()`'s child inherits no surface, audio stream or directory stream**,
  and a U-mode `exec` of an M-mode program fails with ENOEXEC.
- **`system()` and `popen()` run a command's words directly** when there is no
  `/bin/sh`, and an image has none: BusyBox (`apps/busybox`) is a trial.
- **A file mapped shared is written back, not shared**: two processes mapping
  one file see their own pages until `msync`, `munmap` or exit. `MAP_FIXED`
  works only above the heap's limit.
- **An app's AMOs cost a trap each**, about 1,150 cycles: a U-mode AMO can lose an
  update against the other core, so the loader replaces them and the kernel does
  them as LR/SC. Code an app generates at run time is not rewritten.
- **A `malloc` under 128 KiB costs its whole size at once**: picolibc's allocator
  zero-fills every block. From 128 KiB a block is a mapping and costs only the
  pages touched.

## POSIX apps without an MMU (S3)

An app built with `tools/espix-cc --target=esp32s3` runs as Linux runs a program
without an MMU ([USER-MODE.md](USER-MODE.md#the-s3-posix-apps-without-an-mmu)).
Beyond `fork`, isolation and `MAP_FIXED`:

- **LVGL's own statics are shared by every app** (`user/lvgl/liblvgl.shared.esp32s3`):
  a keyboard map set with `lv_keyboard_set_map()` reaches every app, and
  `lv_timer_handler_run_in_period()` keeps one period for all.
- **PSRAM fragments over a long run**: the largest free block falls from 4352 KB
  after boot to 3520 KB after the full suite, so Doom's 3 MiB zone sometimes
  fails.
- **An 800 KB app may not load beside the desktop with a viewer connected**: the
  loader holds the whole file while it allocates the image, and the encoder and
  a Terminal take 1.6 MB. Started before a viewer connects, it loads.
- **`exec` works only from the process's first thread** (ENOTSUP otherwise); a
  `vfork()`'s child may `exec` from any thread.
- **A process is not killed at once during a `vfork()`**: parent and child share
  a task, so each ends at its next syscall.
- **A shared file mapping is a copy**, written back by `msync`, `munmap` and the
  end.

## Filesystem

- **Two FAT volumes at a time**, and logical partitions inside an extended
  partition are not read ([USB-HOST.md](USB-HOST.md#storage)).
- **A directory's mode does not hide what is inside it**: search permission is
  checked on the final component and on the parent of what is created or
  removed, not on every directory on the path.
- **Permission checks apply to processes and sessions, not to espix itself**: a
  task that is neither (SNTP, WiFi, an SSH connection before login) is root.
  `espix_fs_priv_begin()` grants the same to `espix_auth` and the ELF-magic
  probe, and should stay at those two.
- **`confine` is a filesystem boundary only**: other VFSes (`/dev/uart`,
  sockets) bypass it, `getcwd()` returns the true path, and sessions are not
  confined. Without an MMU it is a guardrail.
- **`ls` holds at most 512 entries a directory**, and says so when it stops.
- **Times are whole seconds**, and a volume keeps only the ones its format has.
- **Replacing a file that is open is two steps**: `rename` moves the old one
  aside for its holders, then puts the new one in place. A power cut between
  them leaves the new file under its first name and none under the second.
- **No symbolic links, device nodes or FIFOs**: `symlink` and `mknod` answer
  EPERM. `/dev/stdin`, `/dev/stdout`, `/dev/stderr` and `/dev/fd/N` open the
  caller's own descriptor, as Linux's links do, but are not listed.
- **A kernel command cannot be stopped with Ctrl-Z or ended by force**: `kill -9`
  too asks it to stop, and it ends at its next check.
- **No `/proc/mounts`, `/dev/tty` or `/proc/<pid>/fd`**, and a process's
  `status` has no signal masks: `df` lists nothing, and a shell finds its
  terminal on fds 0-2 instead.
- **`/dev/uart` works but is not listed**: it is IDF's VFS, matched before
  espix's, with no `stat`. `chmod` and `chown` on a device are refused: its mode
  is in the table.
- **Writes to ext4 go through lwext4's experimental extent code** (the port's
  `doc/CAVEATS.md`): a writable mount needs a journal, writing into an unwritten
  extent is ENOTSUP, and every write is a transaction. Read-only is the default.
  Extended attributes are neither read nor written, and reads do not update a
  file's access time, as with Linux's `noatime`.
- **A uid above 65535 on an ext volume is truncated** to its low 16 bits.
- **An NTFS volume's label is not read**: it lives in `$Volume`, not sector 0.

## Users and permissions

- **`sudo` asks for no password**: it authorises on `/etc/sudoers` membership,
  so an unattended authenticated session is a way in. There is no password
  prompt in espix yet (`passwd` takes the password as an argument), and no `su`.
- **Firmware from before `/etc/shadow` cannot read the accounts.** It finds none
  it knows and makes `esp` again, with the default password. The first
  confirmed boot keeps the old files as `/etc/passwd-` and `/etc/group-`: copy
  them back before going back.
- **A group change needs a new login**: groups are resolved when a session
  starts.
- **Eight accounts, twelve groups, eight groups an identity**; membership beyond
  the eighth is silently not carried.
- **A reused uid inherits the previous account's files**: `useradd` hands out the
  lowest free id.

## Shell and console

- **No globbing, scripts or control flow** ([POSIX.md](POSIX.md#shell)).
- **A backgrounded command cannot redirect**: `cmd > f &` and `FOO=1 cmd &` are
  refused, because the redirect belongs to the line and closes when it returns.
- **Kernel messages land on the console mid-typing**, as on Linux; the prompt is
  reissued underneath, and `dmesg -n` quiets the console.
- **Appending past 4 GiB with `>>` is unverified**: the redirect writes through
  stdio, whose seek is 32 bits.

## SSH

- **A client that rekeys is disconnected.** OpenSSH's default limit is 64 GiB for
  `aes256-ctr`, but `RekeyLimit 1G 1h` gets there in an hour.
- **One host key algorithm**, `ecdsa-sha2-nistp256`.
- **A program that ignores SIGHUP keeps its connection's slot** after the client
  has gone, where Linux closes the connection and leaves the program. Eight of
  them, and sshd refuses the next login.
- **One channel per connection**: `ssh -L` with a shell is refused, and each
  forwarded connection takes an SSH connection.

## Networking and time

- **A default build has no `usb0`**: host and NCM share the one OTG peripheral
  and host is the default; `ESPIX_USB_ROLE_DEVICE` brings `usb0` back.
- **One USB storage device at a time on the S3**, and a hub spends host channels
  first; the first device to enumerate wins
  ([USB-HOST.md](USB-HOST.md#hubs-and-more-than-one-device)).
- **Until NTP answers, a cold boot's clock is behind** by however long the board
  was off: it starts from the time saved at the last day's sync or shutdown, or
  the build's date, whichever is later. A soft `reboot` keeps the time.
- **One SSID, no roaming.**

## Display and desktop

- **The desktop costs about 290 KB of PSRAM, running or not**: the image runs
  from PSRAM (LVGL 166 KB, its fonts 121, the desktop 52).
  `CONFIG_ESPIX_DESKTOP=n` gives it back.
- **A terminal's scrollback does not rewrap** when the window widens: libvterm
  0.3.3's `sb_pushline` has no continuation flag.
- **Doom's mouse only turns**: vertical movement is ignored, and a viewer's
  absolute pointer stops turning at the canvas edge, where a USB mouse does not
  (`MOUSE_GAIN` in `doom_espix.c`).
- SDL's gaps are in [SDL.md](SDL.md#what-is-not-there).

## Updates and crash dumps

- **An S31 with a stored core dump runs at a little over half speed**: a
  login's hash takes 473 ms instead of 268, and every boot is as slow until
  the dump is gone. `sudo coredump erase`, then a reboot, brings it back. The
  cause is not known.
- **`/dev/factory` does not exist on the 16 MB table**: `/dev/ota0` and
  `/dev/ota1` take its place, and `upgrade --slots` says which is running.
- **The S31's rootfs has no room for a second kernel** (3.9 MB): `upgrade`
  refuses with "no room", and `flash-ota` removes the known-good copy, and with
  it the rollback, and says so. Rollback works where there is room, as on the
  S3. A rootfs on a disk would give it room
  ([ROADMAP](ROADMAP.md#packages-and-storage)).
- **The update cache is root's to write**: `upgrade --check` as a user reports
  without recording; `sudo upgrade --check` records it.
- **A same-version rebuild counts as an update**: a newer semver, or the same
  one with a new build id, is offered.
- **A crash's dump is overwritten by the next one**: there is one `coredump`
  partition and `CONFIG_ESP_COREDUMP_FLASH_NO_OVERWRITE` is unset.

## Untested

- **Power loss on the rootfs** since espix took the root VFS. Crash safety is
  `lfs.c`'s and unchanged, but no power-pull test has run.
- **An NTP server from DHCP option 42**: only the `pool.ntp.org` fallback has run.
- **`fcntl(F_GETPATH)`**: nothing in espix calls it.
