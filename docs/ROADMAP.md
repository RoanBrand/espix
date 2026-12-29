# espix roadmap

What espix might do next, and what each piece costs. Nothing here is a promise,
and finished work leaves the file. [KNOWN-ISSUES.md](KNOWN-ISSUES.md) has what
is wrong today; [ARCHITECTURE.md](ARCHITECTURE.md) has the decisions these build
on.

The direction: make espix a useful target for existing software. Expose the
primitives Linux programs expect, make apps easy to build, ship and install,
and use real ports to find what is missing.

## Next

The open bugs in [KNOWN-ISSUES](KNOWN-ISSUES.md) come first. Then:

- **Tailscale**, as an app over `/dev/net/tun`
  ([below](#networking-and-time)).
- **A web browser, more games and WebAssembly apps** ([Apps and ports](#apps-and-ports)).
- **USB devices over the network, and Zigbee** ([Networking and time](#networking-and-time)).

The rest is unordered.

## Contents

- [Packages and storage](#packages-and-storage)
- [Apps and ports](#apps-and-ports)
- [Programs built for other systems](#programs-built-for-other-systems)
- [Processes](#processes)
- [The app ABI](#the-app-abi)
- [Filesystem](#filesystem)
- [Shell and services](#shell-and-services)
- [SSH](#ssh)
- [Networking and time](#networking-and-time)
- [Audio](#audio)
- [Memory](#memory)
- [Desktop and graphics](#desktop-and-graphics)
- [Hardware](#hardware)
- [Platform](#platform)

## Packages and storage

- **A package format and a registry.** A package is a manifest plus its files:
  name, version, architecture (`esp32s3`, `esp32s31`; M- or U-mode), the ABI it
  needs, each file with its SHA-256, and its dependencies, the shared libraries
  (`liblvgl.so.9`, `libSDL2.so.2`) included. The registry is a static index;
  GitHub Releases plus Pages is the first host, and the format stays
  independent of it. The loader still checks `DT_NEEDED` at `exec`: the
  registry installs dependencies, the loader enforces them. Signed metadata
  later; a checksum detects corruption, not who published.
  A release's files have such an index already (`tools/ota-files.py`), which
  `upgrade` reads.
- **`upgrade` through `pkg`.** `upgrade` itself keeps the kernel, the loader, libc
  and the libraries espix ships; programs become packages, and it asks `pkg` for
  versions that match the new kernel's ABI, before it installs that kernel. A
  program with none is named, and the user decides.
- **`pkg`**: `search`, `install` (by name or URL), `remove`, `list`, `update`.
  Each download goes to a temporary file, is verified, then renamed into place;
  a shared library another package needs is never replaced or removed under it.
  An app's data (`appdata.conf`) is fetched at install rather than at first
  launch, and the first-launch fetch gains a cancel.
- **An app centre** on the desktop: what is installed and what the registry
  offers, with install and remove, once `pkg` exists.
- **A root filesystem on a USB disk or an SD card.** The S31's flash rootfs has
  about 4 MB to spare, one kernel's worth, and `/bin` and `/lib` are most of
  what fills it, so they move with it. One option beside it: `/etc` kept on
  flash (littlefs), since it decides what starts at boot and how espix behaves,
  which should hold with the disk unplugged; a missing or damaged disk still
  boots, to a shell that can repair it. ext4 can carry it now: listings report
  failures, crashes and pulls replay with nothing lost, and a USB stick reads
  at 11 MB/s and writes at 1.6 MB/s. FAT has no owners or modes to give a
  rootfs.
- **Compressed kernels in `/boot`**, inflated by the loader with the ROM's
  `tinfl`: 1.7 MB in place of 2.6 on the S3 and 2.2 in place of 3.6 on the S31.
  That is room for two kernels and the programs on 8 MB of flash. On the S31's 16 MB
  there is none for two kernels over 3.5 MB: `upgrade` then asks before it gives up
  the running one's copy.

## Apps and ports

- **MicroPython, further**: an `espix` module for the screen, sound and GPIO
  ([apps/micropython](../apps/micropython/README.md)).
- **curl, and TLS for apps**: mbedTLS as a library in `/lib`, from the source the kernel is built with.
  The browser needs both, and Mosquitto and MicroPython gain by them.
- **A web browser**: [NetSurf](https://www.netsurf-browser.org/) in a window, over its framebuffer
  front end. Its JavaScript is optional. The S31's 16 MB may be tight, and the P4 has 32.
- **More games**, as SDL2 or `espix_gfx` ports:
  [Simon Tatham's puzzles](https://www.chiark.greenend.org.uk/~sgtatham/puzzles/) (MIT, with a small
  interface to port), [OpenLara](https://github.com/alexkid77/openlara_esp32p4), which runs on an S31,
  and a Game Boy emulator.
- **WebAssembly apps**: [WAMR](https://github.com/wasm-micro-runtime/wasm-micro-runtime) (Apache-2.0) as
  what starts a `.wasm` file, with WASI over espix's calls. One file for every chip, and a fence around
  an app where there is no MMU.
- **Arduino sketches as apps.** `apps/neopixel` (an IDF app on the S3) has the
  shape: a shim supplies `main()`, runs the global constructors, makes `delay()`
  a cancellation point, and runs `teardown()` on a signal. The direction is an
  Arduino core written over POSIX calls, so a sketch is an ordinary POSIX app on
  both chips (arduino-esp32 has no S31 support), linked statically first; a
  shared `libarduino.so` only if measurement says it pays. An Arduino IDE board
  package whose upload step is `scp` and a unit.
- **ESP-IDF examples as apps**: POSIX-shaped IDF calls first, the IDF
  application model (`app_main`, NVS, stateful drivers) only once something
  needs it.
- **Ports as compatibility tests.** Each port notes in `apps/README.md` what it
  needed from espix (calls, filesystem, sockets, signals, memory), so the ABI
  grows from real programs. Candidates: iperf3, curl, dnsmasq, lighttpd, an mDNS
  client, vsftpd. A small web UI over an espix management API comes before any
  attempt at OpenWrt's LuCI, which needs rpcd, ubus, uci and ucode.
- **raylib, and TinyGL or PortableGL, on SDL2** ([SDL.md](SDL.md)): ports of
  libraries, not kernel work.
- **Showcase apps.** A system monitor over `/proc` and `/sys` (CPU per core,
  processes, internal RAM and PSRAM, network, storage, the thermal zone). The
  music player on `lv_demo_music`, its spectrum fed from the audio pipeline. A
  Thread network view from OpenThread's own neighbour and router tables.
- **Quake 2** stopped at the memory wall: with everything trimmed, the demo map
  needs 15-16.5 MB against 13.5 MB of usable PSRAM. A 24 MB board runs it as it
  is; on 16 MB the engine's statics would have to move into its hunk.

## Programs built for other systems

Two pieces carry all of it. **`binfmt_misc`** is Linux's way to say which program starts which kind of
file, and `binfmt.c` is where it goes. An **emulator of the processor alone** answers the program's system
calls with espix's, so each program is an ordinary espix process, with its own terminal or window and no
computer around it. A processor of the same kind needs no emulator, only a loader.

- **DOS programs** (`.exe`, `.com`): the processor core of [tiny386](https://github.com/hchunhui/tiny386)
  (BSD-3-Clause), whose interface is apart from its PC, and DOS's own calls over espix's files; text goes
  to the terminal and graphics to a window of 256 colours.
- **Linux i386 programs**: the same core, and the calls are espix's already, but for i386's numbers.
- **Windows programs**, a piece at a time: Windows' calls written anew for small ones, as
  [retrowin32](https://github.com/evmar/retrowin32) (Apache-2.0) does. An old one could also have a
  Windows 3.1 of the user's under it, with that program as its only window. Wine is too large for these boards.
- **x86 translated to RISC-V**, not interpreted, on the S31 and the P4:
  [tab5-pc](https://github.com/yejun/tab5-pc) (MIT) and [ESPC386](https://github.com/shuveb/espc386)
  (BSD-3-Clause) reach a 486's speed that way.
- **Linux programs for the S31's own processor**, ready-made: Espressif's Linux for it is musl on the same
  chip. Static ones first; dynamic ones need [musl's `ld.so`](#the-app-abi).
- **Linux programs for the S3's**: FDPIC files, and Xtensa Linux's own call numbers.
- **RISC-V programs on the S3 and Xtensa's on the S31**, emulated. The emulator also gives a program
  addresses of its own, so `fork()` and programs linked for one address run without an MMU.
- **A whole PC in a window**: tiny386 complete, with its disks as files.

A program for an MMU often runs without one: a position-independent one loads anywhere, and Linux itself
loads those so. `fork()` is what it then lacks.

## Processes

- **Signals at any instruction for M-mode apps.** At an interrupt's exit with
  the pc inside the app's image, return to a trampoline that saves the context
  on the app's stack and runs the delivery as task code; Xtensa spills its
  register windows first. A compute loop's handler, Ctrl-Z, a kill that does not
  delete the task, and `exit()` from a thread ending the process then work on
  the S3 too. The same goes for an M-mode app's blocking `recv()` and
  `accept()`, which U-mode's socket wrappers already make interruptible.
- **One copy of a program's code on the S3 too**: each start relocates its own,
  where Linux without an MMU shares it (FDPIC), and can run it from flash.
  Espressif's GCC has no `-mfdpic`; the Xtensa port's maintainer keeps a GCC and
  binutils that do, and a musl for it beside uClibc-ng's support. That build is
  for the `call0` ABI, so an app and the kernel would differ in theirs.
- **Landlock in place of `confine`.** Linux's own way for a process to give up
  all but some directories, for good and for its children, with paths unchanged:
  `landlock_create_ruleset()`, `landlock_add_rule()` and
  `landlock_restrict_self()` over the root a process has now, and more than one
  directory with rights for each. `setpriv --landlock-rule` and units use it, and
  `confine` goes.
- **`fork()` on the S3.** Parent and child share their addresses, and the cache
  MMU swaps their 64 KB pages when one runs after the other, as
  [paulneja's Linux port](https://github.com/paulneja/linux-esp32s3) does. Both
  cores see one mapping, so the two never run at once.
- **`__thread` and a signal to one thread on the S3.** Both are what MicroPython's
  threads and Go need there. Static TLS: an app's block after the kernel's own at
  THREADPTR, in one area for each task, and the loader's `R_XTENSA_TLS_TPOFF`,
  `TLSDESC_FN` and `TLSDESC_ARG` with it. `tkill` of another thread wakes it, and
  its handler runs at that thread's next call.
- **Go on the S3** ([apps/tinygo](../apps/tinygo/README.md)), after those: TinyGo
  compiles for it, but its linker makes no shared object, so GNU ld would link.
- **An out-of-memory killer (S31).** A program can take all the PSRAM, and then
  nothing starts, a login included. Linux ends the largest instead.
- **Capabilities, then saved uids.** `capset()` with a capability set that
  privileged checks consult; then saved uids, for `seteuid()` and `setresuid()`.
- **`dlopen()`.** For M-mode apps through elf_loader's
  `CONFIG_ELF_DYNAMIC_LOAD_SHARED_OBJECT`, resolving the app's own symbols for a
  plugin's callbacks; for U-mode apps by a syscall into the kernel's linker,
  with TLS for a library loaded late. Mosquitto's plugins and
  `SDL_LoadObject()` want it.
- **Load an M-mode app without holding its file**
  (`esp_elf_relocate_source()`): about 800 KB off a load's peak.
- **Decode an M-mode app's crash pc**: elf_loader's `ELF_LOADER_KEEP_DEBUG_ELF`
  and `elf_addr2line.py`, with the runtime base in the fault report.
- **Unpin M-mode apps from core 1 (S31).** They are pinned because only core 1
  has PIE, yet today's apps contain no PIE instruction. Find what the old
  migration fault was, run the suite unpinned, and build apps without
  `xespv`/`xesploop`.
- **espix's own commands and daemons as U-mode processes (S31)**, linked into
  the kernel image as their own section, text shared and data copy-on-write.
- **Drivers for U-mode apps**: GPIO as Linux's `/dev/gpiochip0` and its ioctls,
  which libgpiod's tools use, and RMT with a face of its own, so an app such as
  neopixel runs on the S31.
- **A fairer scheduler**: a periodic pass that moves each app's priority within
  a band by its recent CPU use, as 4.4BSD's decay scheduler did, with `nice` as
  the bias.
- **Libraries built with the kernel, served as files**, as Linux's vDSO is: code
  the firmware already carries, exposed under `/lib`. A libsensors over the
  thermal zone is the first candidate.

## The app ABI

An app carries its own libc and names only what espix publishes
([ARCHITECTURE.md](ARCHITECTURE.md#decisions)); on the S31 its libraries are
Linux's shape ([USER-MODE.md](USER-MODE.md#shared-libraries)). The direction is
one ABI on both chips, and it is Linux's: its generic call numbers (RISC-V's),
structures and values, with espix's own calls only where they earn their place.
picolibc stays the kernel's libc.

- **espix's own calls (16)**, and where each goes. The screen, windows and sound
  (14) stay: Linux's way is a socket to a compositor or a sound server, and here
  the processor draws and mixes, so a direct call costs least. `getaddrinfo` goes
  into libc over `/etc/resolv.conf`, where a signal can end a slow lookup. `vfork`
  stays the S3's: its apps call the kernel on their own stack.
- **A cheaper `poll()`** (S31: 0.3 ms a call, 0.9 beside a socket). IDF's
  `esp_vfs_select()` takes a lock for each descriptor number up to the highest
  asked about, and lwIP's are the last; espix's own wait would ask only the ones
  in the set.

- **The S3's OS calls in the shared libc.** Members that call the OS are copied
  into every S3 app today; they could be bound once when `libc.so` loads.
- **A `libc.so` backed by the kernel's picolibc**: a synthetic file whose pure
  functions are the kernel's copies, saving up to `libc.so`'s size (180 KB on
  the S3, 393 KB on the S31) while apps run. Only an M-mode app can call them;
  an S31 app cannot reach kernel code.
- **A vDSO on the S31**: `clock_gettime` without a trap, from a page the kernel
  keeps current. A syscall costs 2.9 µs.
- **picolibc towards a whole Linux libc**, on every chip: what an app or musl's
  tests ([apps/musl](../apps/musl/README.md)) show is missing, wrong answers
  before missing functions. First: numbers parsed and printed exactly, UTF-8,
  `sigsetjmp` and `open_memstream`.
- **Dynamic programs on musl (S31).** Its `ld.so` needs the page cache below to
  share library text, and C++ a libstdc++ built for it.
- **An app SDK**: `espix-cc`, its headers and libraries as one archive, so an app
  builds without espix's source.
- **Random bases (ASLR)**, which needs library text shared by content rather
  than by address.
- **Per-app export tables** for M-mode apps: a manifest choosing which table an
  app may bind against, so an app with no business calling `esp_wifi_*` cannot.

## Filesystem

- **`SERIAL=` in `/etc/fstab`**, once it is decided how a rule names one
  partition of a disk.
- **ext4 writes that can be trusted.** Power cuts and pulls are covered on a PC
  (`tools/ext4-host`): espix's lwext4 build, under a fixed and a seeded random
  workload, with writes dropped or failing after the Nth, replays cleanly in
  lwext4 and in `e2fsck` and keeps every call that returned before the cut. On
  the S31, panics and pulls during writes replay the same way. Still to do: a
  write that fails once on a device that stays, then `statvfs` for every
  filesystem. The port's MIT extent code keeps the firmware BSD/MIT; upstream's
  would make it GPL-2.0.
- **Fewer ext writes per `write()`.** On a USB stick an ext volume reads at
  11 MB/s and writes at 1.6 MB/s in 64 KB calls, but at 230 KB/s in 4 KB calls.
  lwext4 commits a journal transaction per call and writes the journal
  superblock twice per commit; the metadata's copies in place wait in its
  64-block cache. Nothing in espix caches blocks, inodes or names. In order:
  - Transactions that span calls, committed on a timer and at `fsync`, as JBD2's
    are.
  - A block cache under every disk filesystem (FAT, exFAT, ext, SD later), as
    Linux's buffer cache is: LRU in PSRAM, read-ahead on sequential access,
    contiguous dirty blocks merged into one large USB write, written back on a
    timer and at sync and unmount, with a flush a journal can ask for.

  PSRAM only, sized from the free pool and given back under pressure (the
  reclaimable-cache registry in [Memory](#memory)). The audio read-ahead in
  [Audio](#audio) becomes a user of it.
- **A page cache (S31).** A file's pages are kept only while it is mapped
  ([USER-MODE.md](USER-MODE.md#mappings)). Kept after that, and filled by `read()`
  too, they would save reading it again; a program's text, matched by CRC today,
  would be shared by file. Needs clean pages dropped under pressure, and a file
  known by its ID once it is closed; built on the block cache above.
- **Programs loaded a page at a time (S31)**, as Linux does and `mmap` here already does with a file: a
  page is read when it is first touched. Today a program's whole file is read before it starts, beside the
  pages made from it. What the loader does to the text would then be done to each page as it comes: atomic
  instructions replaced, and copies shared. With the page cache, clean pages can go when memory is short.
- **ext4 extended attributes**, once espix has `getxattr()` and its family:
  FreeBSD's `ext2_extattr.c` (BSD-2-Clause, about 1,000 lines) ported behind
  lwext4's xattr API, as the extent code was; upstream's `ext4_xattr.c` is GPL.
- **exFAT's licence** (Microsoft's patents) checked before it ships on by
  default.
- **SD cards on both chips**: mounted as a USB disk is, and a rootfs option of
  their own beside USB, or swap. The S3 and the S31 each have a two-slot SD
  host (the S31's: SD 3.0, SDIO 3.0, eMMC 4.51, 1- or 4-bit; datasheet v0.6;
  its TRM chapter is unpublished). It starts once there is a board with a slot;
  none here has one.
- **GPT**: partition names and the disk's GUID are not printed. NTFS stays
  recognised and unsupported.
- **Owning the syscalls**, if the triggers arrive ([POSIX.md](POSIX.md#deviations)).

## Shell and services

- **BusyBox, an optional app** (`apps/busybox`, built when named): ash on the
  S31, hush on the S3. Its shell tests and tools are what show the next missing
  interface: `sysinfo()` for `uptime`, and on the S3 its
  `timeout`, which restarts itself with arguments its own parser stops short of.
- **A shell and standard tools in the kernel image**, in `/bin` as the kernel's
  commands are, so there is one with no rootfs. It has to be free of the GPL,
  which would bind every image built on espix. The candidate is toybox (0BSD,
  made for chips without an MMU too), once its `sh`, `awk`, `vi`, `diff`, `tr`
  and `expr` are finished. espix's command language, and the commands it would
  replace, stay until then. These stay after it too: what shows both memories and
  FreeRTOS's tasks (`ps`, `top`, `free`, `dmesg`), what reads the kernel's own
  tables (`mount`, `lsblk`, `lsusb`, `ip`, `host`), accounts and `sudo`,
  `sha256sum` (the SHA hardware), `fetch`, `nano`, and everything that is espix's
  alone.
- **Programs in the shell's pipelines**, `&` after one, and `VAR=x` before a command
  with `&`: the pipe's ends as a program's descriptors, as its redirected files are.
- **Commands with Linux's options and output**: a sweep of every builtin against
  coreutils, procps and bash.
- **More of systemd's keys** ([SERVICES.md](SERVICES.md)): a filesystem view
  (`ProtectSystem=`, `ReadWritePaths=`, over Landlock), `OnCalendar=`,
  `ExecReload=`, and a watchdog (`WatchdogSec=`).
- **A terminfo database, then ncurses as a system library** (`-lncurses`), so
  htop stops building its own.
- **A password prompt**, then `sudo` re-asking and `su`.
- **Faster app start-up**: a program's image kept in PSRAM between runs, given
  back under pressure. Reading it is most of a start (120 ms for BusyBox's shell).

## SSH

- **More than one channel per connection**: a channel table keyed by recipient
  id, a window and a task each. OpenSSH's `ControlMaster` and `ssh-copy-id -s`
  need it.
- **`ssh -R` and `ssh -D`**: a listener for `tcpip-forward`, and SOCKS over
  `direct-tcpip`.
- **Options in `authorized_keys`** (`command=`, `from=`, `restrict`): a key with
  any is refused today.
- **Post-quantum key exchange** (`mlkem768x25519-sha256`), which OpenSSH clients
  prefer and warn about when a server has none.

## Networking and time

- **Tailscale**: [tailscale-embedded](https://github.com/mlevit/tailscale-embedded) (MIT) as `tailscaled`
  and `tailscale`, over `/dev/net/tun`. After its first version: subnet routes and an exit node over
  espix's NAT, MagicDNS names, and IPv6.
- **One set of ciphers for WireGuard, SSH and Tailscale**, fast on both chips. No hardware here does
  ChaCha20-Poly1305 or Curve25519, and the S31's SIMD does not help: its 32-bit additions saturate and it
  has no rotate. Plain code does: the S31 rotates in one instruction, and the VPN server's is the
  reference version, a byte at a time.
- **USB devices over the network**: USB/IP, Linux's own protocol, for a printer, a scanner or a stick
  plugged into espix.
- **A Zigbee coordinator on the S31's radio**, for Zigbee2MQTT and Home Assistant over the network, as
  [esp-coordinator](https://github.com/tostmann/esp-coordinator) is on the C6. Over Ethernet, WiFi and
  Zigbee need not share the radio's time. Thread has the same radio.
- **A firewall.**
- **rtnetlink that sets and tells**: `ip addr add` and the rest from any `ip`, and
  `ip monitor`'s news of changes; IPv6's routes and neighbours in its lists.
- **VNC over TLS** (VeNCrypt): RFB's own password is one DES challenge, and what
  follows is unencrypted.
- **ESP-NOW as `/dev/espnow`**, espix's first device driver of its own: frames
  in and out, peers as configuration, the file mode as the permission.
- **WiFi roaming and more than one network.**
- **WiFi power save, if a link needs it.** Holding it off changed nothing on the
  access point here (login, scp and ping measured the same). If built:
  requests counted, tied to a task and released by the reaper, and naming a
  quality rather than an IDF mode.
- **NFS**: handles as (offset, length) into a path pool (~72 KB for 2,000 paths,
  against 264 KB now), NLM locking into the kernel's own locks, more than one
  request at a time, then NFSv4 (weeks: COMPOUND, a pseudo-filesystem, leases).
- **SMB**: named streams, so macOS stops writing `._` files; CHANGE_NOTIFY;
  locks in the kernel's table (`espix_fs_lock()`), where every one is granted
  today; NT ACLs from espix's owners and modes; encryption.

## Audio

- **Read-ahead above the filesystem**: a prefetch 32-64 kB ahead of the decoder,
  shared by file and URL sources. A 44.1 kHz WAV sits at the edge of what USB
  and littlefs read in time.
- **Reads sized to the medium**, and the USB transfer size to amortise BOT.
- **littlefs tuning**, once internal RAM allows a larger cache.
- **The S3's 64 KB data cache**, once it has 32 KB more of internal RAM to give:
  LVGL draws 12% faster with it, Doom 2%.
- **Negotiate the sink's rate** before resampling: pass PCM through when the
  sink takes the source's rate.
- **Codec settings computed**: intersect what espix encodes with what the sink
  advertises, then de-rate to what the link was measured to hold.
- **MIDI**: a synth service with a raw-MIDI API, or for Doom alone an OPL
  emulator with the WAD's GENMIDI ([SDL.md](SDL.md#what-is-not-there)).

## Memory

Internal RAM is the scarce pool (about 296 KB, Bluetooth Classic taking a large
share); PSRAM is 13 MB.

- **A smaller session**: what a connection's task really needs, and what can move
  to PSRAM beyond DMA and latency-critical buffers.
  `CONFIG_ESPIX_SSH_MAX_SESSIONS` is the blunt lever.
- **Budgets per subsystem**, enforced where the allocation is made.
- **A reclaimable-cache registry, then a reaper**: caches register a size, a
  priority and an eviction callback; when an allocation that must succeed would
  fail, the least important is evicted. PSRAM only.
- **Swap for U-mode apps (S31)**: access sampled by clearing the A bit and
  counting faults, a swap device on USB or SD rather than flash, and pages that
  never swap (kernel, page tables, DMA buffers, locked pages).
- **S3 app stacks sized by measurement**, rather than 16 KB for all.
- **The arena's bookkeeping measured once**, so a region is the right size the
  first time and the verify loop becomes an assertion.
- **Table sizes from measurement**: `ESPIX_PROC_MAX`, `ESPIX_FS_FD_MAX`,
  `ESPIX_FS_DIRS`.

## Desktop and graphics

Measured with `lvgl-demo benchmark` at 800x600: the S31 36 FPS (22 ms to
render, 5 to present), the S3 27 FPS.

- **A full-screen app beside a sleeping desktop.** The desktop frees its
  surfaces and LVGL's draw buffers but keeps its windows, their order and the
  terminals' sessions, and draws it all again when the screen comes back.
- **A full-screen request from the app itself**, so `SDL_WINDOW_FULLSCREEN` no
  longer needs `X-Espix-StopDesktop` in the desktop entry.
- **Drawing lists in more places** ([GRAPHICS.md](GRAPHICS.md)). SDL's renderer makes them.
  - **An LVGL draw unit for apps and one for the desktop's text**: its fills, images and
    letters as lists, which needs LVGL's tasks gathered before they are drawn. Letters are
    small, and worth the hardware only by the dozen.
  - **A blend that also scales**: two steps with a buffer between them. Sprites that grow are
    the processor's today.
  - **Lists that are not waited for**: the app goes on with the next frame while the hardware
    draws this one, and a surface knows until when it is in use. A port of
    [Quake to the P4](https://github.com/lukes-assistant/esp32-quake/pull/1) gained 5% by it.
  - **A software renderer's bands in internal RAM**, copied out to PSRAM by the DMA while the next
    one is drawn: another 5% there.
- **Faster drawing on the S3.** Measured there: GDMA copies large areas at 19 Mpx/s to the
  processor's 16, and leaves it free; SIMD does nothing for copies and fills, which wait for
  PSRAM. A blend is half arithmetic, 22 cycles a pixel, so SIMD could gain there, but a task's
  first SIMD instruction ties it to one core.
- **Other graphics libraries on these lists**: pixman's fill, copy and composite, which cairo and
  Wayland compositors draw by; raylib's software renderer; and for TinyGL or PortableGL the
  clear and the copy to the window.
- **Windows that never tear**: SDL draws into two surfaces in turn, as
  `espix_gfx_attach()` allows, for an app that can spare the memory.
- **A full-screen flip**, as KMS does: a present costs 2, 10 and 20 ms at
  320x240, 800x600 and 1280x800 on the S31. Worth it for a double-buffered app
  at a large mode. Windows already attach their surfaces.
- **Load the desktop when it starts**, not at boot: LVGL and the desktop as a
  module on the rootfs, giving ~290 KB of PSRAM back while it is stopped. Fonts
  can go first, as LVGL binary fonts.
- **The desktop entry format**: an image `Icon=`, `Categories` as submenus,
  `Path=`, and apps run as the desktop's user rather than root.
- **A clipboard** (RFB cut text both ways), **notifications**, **a light theme**
  and **a wallpaper** (a 960 KB surface at 800x600).
- **A 24-bit canvas.** Surfaces can be XRGB8888; the canvas and the desktop are
  RGB565. It needs LVGL's RGB888 drawing and the RFB conversion, and costs half
  as much memory again.
- **Moving pixels**: updates sent before they are asked for (RFB's ContinuousUpdates and
  Fence, which TigerVNC has), packed while the one before is still on its way; a palette
  taken from an app that draws in 256 colours, instead of found again; a two-buffer canvas
  so an update never mixes frames.
- **Terminals**: send the libvterm patches upstream, find where the S31's
  500-line listing spends 0.77 s, console scrollback, and an anti-aliased console
  font where LVGL is built.
- **A Wayland wire protocol**, only once a real client wants one.

## Hardware

From the S31's datasheet v0.6 and TRM v0.2 where it says; the TRM's CPU, cache
and permission chapters are still unpublished.

- **Every ESP32 model, in time**, the P4 first. The ESP32, S2, C5 and C61 take PSRAM,
  which espix needs today; the C3, C6 and H2 do not, and need a much smaller espix.
- **A physical display and touch.** The P4 with a 10.1" MIPI DSI touchscreen:
  the desktop on the panel, VNC beside it, and the console as a framebuffer
  console. The LCD_CAM of the S3 and the S31 drives RGB and i8080 panels, and SPI
  the small ones; neither has DSI. The P4 has the S31's PPA, 2D-DMA and JPEG codec, and
  `draw_hw.c` compiles for it; the costs in `draw.c` are to be measured there.
- **A camera, as Linux exposes one**: a `/dev/video0` with a V4L2-shaped
  interface, so existing software can use it. The S31 takes a DVP sensor through
  LCD_CAM (8- or 16-bit, YUV and RGB conversion in hardware, no MIPI CSI); its
  JPEG codec encodes 720p at 30 fps for a network stream. The P4 has CSI.
- **H.264 video, decoded in software** on the S31 and the P4. Neither has an
  H.264 decoder in hardware (the P4's codec only encodes), and both have a JPEG
  codec, so MJPEG is the cheap path today; H.264 buys file size and camera
  streams. `esp_h264`'s decoder (tinyH264, Baseline only, with an S31
  assembly path) already does 640x480 at 15.4 fps and 720p at 5.6 on the S31
  ([DISPLAY.md](DISPLAY.md#video)), so 24 fps at 480p needs about 1.6x. (x264
  is an encoder; FFmpeg's decoder and openh264 are the other starting points.)
  - Profile `esp_h264` first: which of entropy decoding, motion compensation,
    the inverse transform and deblocking takes the frame, and how much of it
    the existing assembly already covers.
  - Then SIMD where the profile points: luma's 6-tap interpolation, the 4x4
    inverse transform and the deblocking filter suit 128-bit lanes (one core
    on the S31, per datasheet v0.6). CAVLC parsing stays scalar.
  - Shape the input: transcode to Constrained Baseline (CAVLC, no B-frames) at
    the window's size, as players on small hardware do. Skipping the
    deblocking filter is the last lever, paid in quality.
  - The PPA takes YUV420 and writes RGB565 scaled (TRM v0.2 §22.3), so colour
    conversion and scaling cost no CPU; the other core can take the entropy
    decoding or the present.
  - Memory decides between the chips. Reference frames live in PSRAM and
    motion compensation reads them scattered: the S31 has one shared 64 KB
    D-cache and no L2, so the P4, at 400 MHz with an L2 cache, is the likelier
    one at 720p.
  - Around it: MP4 demuxing (minimp4), AAC audio, and the codec's patent terms
    before it ships on by default.
- **USB serial adapters** as `/dev/ttyUSB0`, and Linux's usbfs for libusb: radio receivers then hear
  meters and sensors at 433 and 868 MHz, which no ESP32's own radio does.
- **HDMI on the P4**, through a bridge chip: the monitor's modes read from it, plugging noticed, and sound.
- **Addresses of their own for programs on the P4 and the S3**, through the page table that maps PSRAM, as
  [GrieferPig's Linux](https://github.com/GrieferPig/esp32-s31-p4-linux) does on the P4 (GPL: the idea only).
- **USB HID gamepads**, for Doom and SDL.
- **More USB on the S31**: two storage devices behind a hub (16 host channels;
  untried), and its USB DMA buffers in PSRAM (`USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM`,
  untried), off the scarce internal heap.
- **USB host power**: VBUS switching from the board, if a hub cannot power it.
  Switching between host and device at run time is rejected: it links both
  stacks.

## Platform

- **IDF past v6.1.1**: bisect the S31 heap regression on `release/v6.1`
  ([DEVELOPING](DEVELOPING.md#esp-idf)) before espix follows the branch again. It has a newer
  OpenThread, fixes to DNS64 and to Thread beside Bluetooth and WiFi, and a border
  router library that no longer depends on `FD_SETSIZE`, so the Thread build could
  have 128 descriptors too.
- **A smaller image for the S3**, whose kernel is copied to its 8 MB of PSRAM:
  fonts and certificates are 200 KB of it.
- **A test runner that respects memory.** Suites declare what they need
  (`RESOURCES:` already exists) so the runner never schedules together the
  suites that exhaust internal RAM; a full S31 run at `-j 4` falls to 27 KB
  ([KNOWN-ISSUES](KNOWN-ISSUES.md#network-and-memory)).
- **The S31's flasher stub**: esptool ships one, so `--no-stub` can go after one
  serial flash confirms 921600.
- **Real IRAM for a loaded app**: a section slot for `.iram1.*` in the loader, a
  link that keeps it, and a budget, since internal RAM is the heap.
- **An S3 with 4 MB of flash.** The kernel's slot ends at 4 MB, so it needs no other
  layout, only one without `storage`: `/` in memory, made by the kernel at each start,
  with `/etc`'s settings in NVS. Missing: that root and a boot that does not expect
  `/lib/libc.so` or accounts on it, a table without `storage`, an image built for 4 MB,
  and a loader with nothing to mount. An SD card or a USB disk could be `/` later
  ([above](#packages-and-storage)).
- **Updating Espressif's bootloader**, the one that starts our loader; the loader
  is updated already. IDF's `esp_ota` writes one, and the S31's ROM can
  fall back to a second copy, whose place an eFuse names, while the first is
  replaced. The S3's cannot, so
  there a power cut in that moment needs a cable.
- **A board without PSRAM**: the kernel does not link with `CONFIG_SPIRAM=n`.
- **`wall`, and a power-off that stays off.** `poweroff` always arms the wake
  timer, deliberately, so a headless board is never gone for good.
