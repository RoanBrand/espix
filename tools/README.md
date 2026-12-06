# tools

Host-side tooling.

## espix

Selects the target this tree builds for, and its board, and remembers them in
`.espix/` (gitignored). Everything else -- `make build`, `tools/idf.sh` -- reads
that. `tools/espix config` runs `idf.py menuconfig` for the selected target,
`tools/espix host` shows and edits the LAN address map (below), `tools/espix
reset` drops its saved `sdkconfig.<target>` and board, and `tools/espix status`
prints what is selected.

```bash
tools/espix              # interactive menu: target, board, hosts, menuconfig, reset
tools/espix target s31
tools/espix status
```

Each target has its own `sdkconfig.<target>` and `build-<target>/`, so switching
does not rebuild the other. S3 and S31 are listed; the P4 is listed as planned.

## .espix/hosts (LAN addresses)

Where each board is, for everything that reaches it over the network:
`make flash-ota`, `tools/esp.sh`, and the test suite all resolve through it,
so an address is written down once, not in each script. Gitignored, like the
rest of `.espix/`.

```
# .espix/hosts -- <model> <iface> <address>
s3   wifi 192.168.110.55
s31  wifi 192.168.110.254
s31  eth  192.168.110.203
```

`model` is `s3`/`s31` (`esp32s3`/`esp32s31` are accepted too). `iface` is
free-form, but resolvers try `eth`, then `wifi`, then `usb`, probing TCP port
22, so a board with a cable is used over it without being told. `ESPIX_HOST`
overrides everything; `ESPIX_IFACE` pins one interface.

```bash
tools/espix host                           # list
tools/espix host s31 eth 192.168.110.203   # set
tools/espix host s31 eth -                 # remove
tools/espix host --init                    # create from tools/hosts.example
```

A fresh checkout has no `.espix/hosts`; set it up before the first network
command.

## backup-flash.sh

Dumps a board's whole SPI flash to `~/S31-backups/<target>-<mac>.bin`, before
anything is written to it. The name is the chip's own MAC -- unique per board,
and the same thing espix uses for the device's network name -- so two boards
never collide. A `.txt` sidecar records the MAC, flash size, date and SHA-256,
and the read is verified by a second pass. Override the directory with
`ESPIX_BACKUP_DIR` and the speed with `BAUD`.

```bash
tools/espix target s31
tools/backup-flash.sh                 # detect the port, or pass /dev/...
```

## ota-merge.py

Merges the per-board `espix-ota.json` files `tools/ota-manifest.sh` writes into
the one manifest a release publishes, rewriting each entry's `url` to the tag
being released. `release.sh` runs it over `build-*/espix-ota.json`, so `make release-all` (or
`make release` once per target) produces one release whose manifest serves all
of them.

## build-apps.sh

Builds every project under `apps/` and stages the ELFs into `fsroot/bin/`, so
the rootfs image carries them. The firmware build runs it automatically —
apps are separate IDF projects rather than components, so without it `idf.py
build` produces no apps at all and a fresh clone would flash an empty `/bin`.

```bash
./tools/build-apps.sh          # all apps
./tools/build-apps.sh hello    # just one
```

An app whose staged binary is already newer than its sources is skipped, so the
usual cost to a firmware build is under a second. Turn it off entirely while
iterating on the firmware alone:

```bash
idf.py -DESPIX_BUILD_APPS=OFF build
```

An app is a plain CMake project built by `espix-cc` (`cmake/espix-uapp.cmake`)
and staged as `<name>`: U-mode on the S31, without an MMU on the S3. Its build
directory is `apps/<name>/build-<target>/`, which keeps the symbols for
`addr2line`; the staged copy is stripped. One that is an IDF project instead
(neopixel) is built by `idf.py`, and one with an executable `build.sh` and no
CMake project (htop, over autotools) builds itself: `build.sh <target> <staged>`,
its output in `apps/<name>/build.log`.

An S3 app resolves its names when it is loaded, so a missing one would fail
only on the board. Each is checked once staged: `check-abi.py --app` fails the
build for a name that neither `libc.so` nor the kernel's tables answer.

An app needing build-time environment beyond `sdkconfig.defaults` puts it in
`apps/<name>/build.env`; `apps/neopixel/build.env` is the example, carrying the
`ARDUINO_SKIP_TICK_CHECK` that Arduino's 1000Hz assertion requires.

## patch-littlefs.py

Adds `esp_littlefs_setattr`/`getattr`/`removeattr` to the copy of
`joltwallet/littlefs` the component manager downloads, which is where espix
stores a file's mode. The port uses LittleFS user attributes itself, for mtime,
but exposes neither them nor the `lfs_t *` they need — and ESP-IDF's VFS has no
chmod hook to route around it. See [../docs/UPSTREAM.md](../docs/UPSTREAM.md).

The firmware build runs it from a CMake hook, after `project()` because that is
when the download happens. It is idempotent, and it fails the build with a clear
message rather than skipping if the pinned version or either anchor moves —
silently doing nothing would surface as an undefined reference pointing at
espix instead of at the real cause.

```bash
./tools/patch-littlefs.py      # applied automatically; safe to run by hand
```

**Temporary by construction.** `esp_littlefs-attrs.patch` is the same change as
a plain diff, ready to send to joltwallet/esp_littlefs. When it is upstreamed,
delete both files and the `execute_process()` block in the top-level
`CMakeLists.txt`, and bump the version in `main/idf_component.yml`.

## espix-cc

The C compiler for POSIX apps (docs/USER-MODE.md), as `musl-gcc` is for musl:
the toolchain's gcc with espix's picolibc (`build-libc.sh`, below) and `libespix`
(espix's OS layer, `user/libespix/`). Every build defines `ESPIX_POSIX_APP`, and `ESPIX_UMODE_APP`
or `ESPIX_NOMMU_APP` for the kind.

```bash
./tools/espix-cc -Os -o hello apps/hello/main/hello.c                     # the S31
./tools/espix-cc --target=esp32s3 -Os -o hello apps/hello/main/hello.c    # the S3
```

`-static` links all of libc into the app instead of using `/lib/libc.so`.

- **The S31** (the default): an executable at `0x10000` that needs `libc.so`
  (`DT_NEEDED`), run in U-mode in an address space of its own; the kernel binds
  it by name at `exec`. `-fPIE -pie` makes a position-independent one, moved to
  `0x10000`. Built without the PIE SIMD extension and the hardware loop, which
  exist only on core 1. `-static` uses `user/uapp.ld` and wraps `libespix`'s
  allocator over picolibc's, as `libc.so` does inside, so a `malloc` of 128 KiB
  or more is a mapping.
- **The S3** (`--target=esp32s3`): a shared object the loader relocates and binds
  to `libc.so` by name, linking libc's per-app part and the note naming the
  `libc.so` build; `malloc`, threads and signals are the kernel's. Its syscalls
  are direct calls.

`espix-cc --strip <in> <out>` (with the same `--target`) makes the copy to stage:
without debug info on the S31, and on the S3 without anything the loader does
not read, which leaves it the size of the same app built by IDF.
`cmake/espix-uapp.cmake` is the CMake toolchain file over it, its chip chosen
with `-DESPIX_TARGET`; it takes the archiver from `espix-cc --tool=ar` (and
`--tool=ranlib`), since the host's cannot index the target's objects.

`libespix.a` is built into `user/build/` (or `user/build-<target>/`) when a
source is newer, and on the S31 `libespix-pic.a`, its build for `libc.so`, and
`crt0.o` and `crt1.o`; `espix-cc --target=<t> --build-lib` builds only those and
prints `libespix.a`'s path. Both use the 64-bit `off_t` of `cmake/offt64.h`. An app on the
screen or audio adds `components/espix_{proc,display,audio}/include` for their
headers, as its M-mode build does.

## build-libc.sh, libc-split.py

The apps' own picolibc: the source the toolchain's was built from (Espressif's
`esp-1.8.10_20251204`), with espix's options, into `build-libc-<target>/`.
`espix-cc` builds it when it is missing, and every app links it; `build-apps.sh`
stages the target's `libc.so` as `fsroot/lib/libc.so`.

```bash
./tools/build-libc.sh esp32s31    # fetches the source and meson once, under build-libc-src/
```

- errno is a call (`__errno`) and picolibc keeps nothing thread-local. stdin,
  stdout and stderr are streams over fds 0-2; math sets errno; `%b` formats.
  UTF-8 is off: in this picolibc it makes the double printf read the locale,
  which the S3 shares. Atomic `ungetc` is off too: stdio locks anyway, and
  `libc.so` has no AMOs.
- **The S31's** `split/libc.so` is all of libc with libespix's OS layer inside
  (`libespix-pic.a`), position-independent, its data each process's own; `-static`
  apps link `split/libc-all.a`. `libc-split.py --whole` drops only what libespix
  replaces, and what needs a name nothing defines. picolibc's allocator is
  renamed `__real_*` under libespix's (`user/libespix/malloc.c`); calls inside
  libc bind inside it, except the allocator's, which an app may replace
  (`user/libc.dynlist`). The toolchain builds some of libgcc position-dependent,
  which a shared object cannot hold: those helpers come from LLVM's compiler-rt
  (esp-clang's) and `user/libespix/rt.c`. The build fails on an AMO or a text
  relocation, and on a name `user/libc.exports.esp32s31` lists that `libc.so` no
  longer exports, since apps bind to those: an ABI break wants a new SONAME.
  `--update-exports` records the current list.
- **The S3's** `libc-split.py` sorts `libc.a` into `split/libc-app.a`, what each
  app links (members that own data, allocate, call the OS, or need one that
  does), and `split/libc-shared.a`, pure code with no data at all. The OS is
  libespix plus what the kernel provides (`user/libc-os.esp32s3`): picolibc's
  version of those is never used. `--why <name>` prints the chain that makes a
  function private. The shared part is linked as `split/libc.so`, a shared object
  (`split/libc.syms` lists its names), and `split/abi-note.o` is the note an app
  links, naming that build. It reaches outside itself only for `__errno`,
  libc's locks and libgcc's helpers, which the kernel answers.

## build-lvgl-so.sh

`/lib/liblvgl.so.9`: the LVGL tree the firmware build fetched, configured by
`user/lvgl/lv_conf.h`, into `build-lvgl-<target>/` for LVGL apps that share one
copy (`cmake/espix-lvgl.cmake`, `SHARED`, which runs it).

```bash
./tools/build-lvgl-so.sh esp32s31    # or esp32s3; --update-exports records a new export list
```

- Its `lv_conf.h` is the ABI: an app built against the library compiles with it,
  so a structure it moves is a break, as a name gone from
  `user/lvgl/liblvgl.exports.<target>` is.
- Calls inside it bind inside it (`-Bsymbolic-functions`), so only its calls into
  `libc.so` go through the PLT.
- On the S31 every name it needs is `libc.so`'s, checked when it is built. On the
  S3 `check-abi.py --app` checks them against `libc.so` and the kernel, LVGL's
  state is per process (`LV_ENABLE_GLOBAL_CUSTOM`, `user/lvgl/lv_global_espix.c`),
  and a writable name not in `user/lvgl/liblvgl.shared.esp32s3`, which every
  process would share, fails the build.
- `build-apps.sh` stages it beside `libc.so` only when an app it stages links it.

## patch-umode.py

Patches IDF's three RISC-V trap entries (`vectors.S`'s exception and interrupt
handlers, and the IPC interrupt's) so a trap from U-mode switches to the task's
kernel stack, an exit to U switches back, and each task's privilege is kept in
its interrupt frame. Everything is inside `#if CONFIG_ESPIX_UMODE`, so other
targets and other projects on the same IDF tree compile as before. Applied by
the build; `git checkout` the two files in IDF to undo it.

## patch-lwext4.py

Fetches `huming2207/esp_lwext4` and its `gkostka/lwext4` core at pinned commits
into the gitignored `external/esp_lwext4`, then teaches the core the two things it
needs that upstream lacks — both in the *core* rather than in the port around it.

It is not a component manager dependency because the manager hashes every file of
a git dependency, the submodule's `lwext4/.git` file included, and that file holds
a relative path to the downloader's own cache: the hash in the lock file
matched only on the machine that wrote it, and a fresh clone anywhere else failed
its first configure with "The downloaded component is corrupted".

`lwext4-csum-seed.patch` is the metadata checksum seed, which is what a volume made
by e2fsprogs 1.47 or later needs. `mke2fs` enables `metadata_csum_seed` by default
now, so every metadata checksum on such a volume is seeded from the superblock
rather than from the filesystem UUID — and the core, seeding from the UUID in eight
places, refused the volume at mount. Correctly enough, since the feature was not
implemented; the effect was that espix could not read any ext4 volume a current
Linux creates. See [../docs/KNOWN-ISSUES.md](../docs/KNOWN-ISSUES.md).

`lwext4-fwrite-error.patch` is the one that matters before anything writes to an
ext volume. `ext4_fwrite()` overwrites the error that sent it to its `Finish` label
with the result of releasing the inode reference, so a failed block write can
*commit* its transaction instead of aborting — and the caller is told the operation
succeeded. See [../docs/ROADMAP.md](../docs/ROADMAP.md), which is where the write
milestone is staged, and
[../components/espix_fs/ext.c](../components/espix_fs/ext.c) for why that milestone
is read-only until this lands.

The firmware build runs it from a CMake hook *before* `project()`, so the
component exists when IDF collects components, and adds the directory to
`EXTRA_COMPONENT_DIRS`. A stamp naming both commits and both patches makes it a
no-op on every later configure; change any of them and it fetches and patches
afresh. Delete `external/` to force the same.

```bash
./tools/patch-lwext4.py        # applied automatically; safe to run by hand
```

Unlike the other patch scripts here it *applies* patch files rather than repeating
the change in Python, and that is deliberate: between them the changes are ten
files, eight functions and a two-line fix, so a second copy in this directory would
be one more thing to keep in step. This way the patch that gets applied and the
patch that goes upstream are the same bytes.

**Temporary by construction.** Both are plain diffs, ready to send to
`gkostka/lwext4` — the core, not the port around it. The port would pick them up by
bumping its submodule. When they land, drop the patching from this script along
with the two patches, and bump `PORT_REVISION`/`CORE_REVISION` in it.

## patch-libc-offt.py

Keeps `_lseek_r`'s 32-bit ABI, now that `off_t` is 64 bits. `cmake/offt64.h` widens
the public `off_t` for the whole firmware — that is what lets a file over 4 GiB be
reported and seeked — and redirects every `lseek()` it compiles to espix's 64-bit
`lseek64`, the way glibc's `_FILE_OFFSET_BITS=64` does. The plain `lseek` symbol
stays 32-bit, because the *prebuilt* picolibc's `fdopen()` and `fseek()` bind to it
by name. It is esp_libc's, compiled without the force-include for that reason, and
it calls `_lseek_r` with a 32-bit offset.

IDF defines `_lseek_r` as an alias for `esp_vfs_lseek`, which follows `off_t`. So
this turns it into a real 32-bit function that calls the 64-bit one beneath it, and
fails a result that does not fit with `EOVERFLOW`. Followed the type, the boundary
reads 64 bits where its caller wrote 32, and every `fseek()` lands somewhere else —
measured, as a 12 KB SFTP upload failing with `seek failed`. stdio's own seeking
stays limited to 4 GiB — a property of the prebuilt libc rather than a choice, and
the reason espix's SFTP transfer path has to move off `FILE*` to go beyond it. See
[../docs/KNOWN-ISSUES.md](../docs/KNOWN-ISSUES.md).

One file, in IDF. Under newlib it took three, one of them a line in the compiler
toolchain's own `reent.h`; with esp_libc keeping libc's own `off_t`, the stock
declarations agree with their callers and none of that is needed.

```bash
./tools/patch-libc-offt.py --idf-path "$IDF_PATH"    # or IDF_PATH=... with no argument
```

**Temporary by construction.** `esp_libc-lseek-abi.patch` is the same change as a
plain diff, ready to send to espressif/esp-idf. When it lands, delete both files
and the `execute_process()` block in the top-level `CMakeLists.txt`.

Unlike the other patch scripts this one is not about a *bug*: it is about an ABI
that was implicit while `off_t` was 32 bits, and stopped being implicit when a
project widened the type. The better fix upstream is a Kconfig knob for 64-bit
`off_t`, which would make the width explicit; there is none today.

## check-abi.py

Fails the build if the app ABI is inconsistent: a name espix publishes twice, an
entry an earlier table already answers for, or a name `elf_loader`'s own IDF
table would answer that neither espix publishes nor libespix defines (those
tables are off, so espix is the one definition; libc is the app's own). An app would otherwise find out as `undefined symbol`,
at load, on a device.

The build runs it after the link — a `POST_BUILD` step rather than a
configure-time hook like the patch scripts above, because there is no ELF to read
until then. It costs the image nothing, which is the whole reason it is not a
`_Static_assert`: naming a function to prove it exists is what pulls it in.

```bash
python3 tools/check-abi.py --elf build-esp32s3/espix.elf --nm <toolchain>/xtensa-esp32s3-elf-nm
```

## syscalls.py

Checks the syscall list (`components/espix_proc/include/espix_syscall.h`)
against Linux's rv32 numbers, which it carries for the calls espix shares: each
call in the Linux list must be Linux's number, each of espix's own at 2048 or
above, and no two the same. It also keeps the table in docs/POSIX.md the list.
The build runs `--check` after check-abi; `--write` rewrites the table after a
change to the list.

```bash
python3 tools/syscalls.py --write
```

## gen-fonts.sh

Regenerates the desktop's fonts and icons in `components/espix_lvgl/fonts/`:
Inter for the interface, DejaVu Sans Mono and Terminus for the terminal, Lucide
for icons, and LVGL's FontAwesome subset merged into the interface sizes so
`LV_SYMBOL_*` keeps working. Every download is pinned by version and sha256 and
cached in the work directory, and `lv_font_conv` is pinned too. The output is
committed with each font's licence, so only a change of font or size needs it,
and it needs Node (`npx`).

```bash
./tools/gen-fonts.sh             # cache in $TMPDIR/espix-gen-fonts
```

## gen-console-font.py

The on-screen console's font: Terminus 8x16, regular and bold, as plain 1-bpp
bitmaps it draws without LVGL, in `components/espix_display/font_console.c`.
It reads the committed Terminus fonts that `gen-fonts.sh` makes, so it needs
only Python; `gen-fonts.sh` runs it last.

```bash
python3 tools/gen-console-font.py
```

## fetch-libvterm.py

Fetches libvterm's release tarball, pinned by sha256, into the gitignored
`external/libvterm`, and applies `libvterm-screen-ring.patch` and
`libvterm-cell-chars.patch` with `git apply`, checking each landed;
`components/libvterm` builds it (its README says what the patches do). The
firmware build runs it before `project()`, and a stamp naming the tarball and
each patch makes every later configure a no-op until one of them changes.

## desktop-bench.py

What the desktop costs a viewer, measured on the socket by `tests/lib/rfb.py`:
first paint, a window drag (bytes and CopyRects per motion), a keystroke in the
terminal (bytes and round trip), and a long listing (seconds and bytes). The
desktop must be up with a terminal focused; coordinates come from `desktop ls`.
ZRLE unless `--hextile`.

```bash
./tools/desktop-bench.py <host> --title 400,112 --type-at 400,300
```

## Deploying an app

Build it on the host, copy it over, run it by name:

```bash
# 1. Build the app (a standalone IDF project producing a loadable ELF)
cd apps/hello
idf.py -G 'Unix Makefiles' set-target esp32s3    # once; enables `idf.py elf`
idf.py elf                                       # -> build/hello.app.elf

# 2. Copy it to the device and run it
scp build/hello.app.elf esp@esp32s3-cb5d74:/bin/hello
ssh esp@esp32s3-cb5d74 -t 'hello world'
```

No `-O` flag: espix implements the SFTP subsystem, which is what `scp` uses by
default from OpenSSH 9 onwards.

Baking apps into the filesystem image is how the rootfs gets its initial
contents. `make flash-fs` builds that image from `fsroot/` and writes it:

```bash
make flash-fs
```

`scp` is still how you iterate — it does not disturb the rest of the filesystem,
where `make flash-fs` replaces all of it.

`make flash-fs` replaces the whole filesystem, losing anything created on the
device, which is why it is separate from `make flash`: a firmware flash updates
the kernel and loader and leaves the filesystem alone. The image is sized to its
contents and grown to the partition by the kernel on first mount, so it is a few
hundred KB rather than the whole partition.

## What belongs here later

- A wrapper that builds an app and copies it across in one go.
- Host-side coredump/backtrace decoding for the fault records `dmesg` reports.
