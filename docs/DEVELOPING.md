# Building espix

How to build the firmware and write it to a board. To write a program for espix,
see [apps/README.md](../apps/README.md) and
[espix-cc](../tools/README.md#espix-cc): that needs no firmware build.

- [ESP-IDF](#esp-idf)
- [Choosing a target](#choosing-a-target)
- [Building and flashing](#building-and-flashing)
- [Updating a board](#updating-a-board)
- [S3 modules](#s3-modules)
- [After changing ESP-IDF versions](#after-changing-esp-idf-versions)
- [When something crashes](#when-something-crashes)

## ESP-IDF

espix is built and tested on **ESP-IDF v6.1.1**, the tag:

```bash
git clone -b v6.1.1 --recursive https://github.com/espressif/esp-idf ~/esp/esp-idf
~/esp/esp-idf/install.sh esp32s3,esp32s31
```

An older one is refused: espix needs the PSA Crypto of Mbed TLS 4. The
`release/v6.1` branch past the tag is not supported yet: at 1c8a2feb81 the S31's
internal heap runs out under the test suite's load, where v6.1.1 keeps 19 KB.

Nothing needs sourcing. `tools/idf.sh` finds an IDF where `IDF_PATH` points, or in
`~/.espressif/*/esp-idf`, `~/esp/esp-idf`, `~/esp/*/esp-idf`, `~/esp-idf*` or
`/opt/esp-idf`. Build with `make`, not with a bare `idf.py`, which writes a `build/`
and an `sdkconfig` that nothing here reads.

The first build downloads the components, at the versions in
`dependencies.lock.<target>`.

## Choosing a target

```bash
make menu                 # target, board and options, remembered
tools/espix target s31    # or s3, without the menu
```

Each target has its own `sdkconfig.<target>` and `build-<target>/`, so switching
does not rebuild the other. `tools/espix config` opens `menuconfig`, and
`tools/espix reset` goes back to the defaults.

## Building and flashing

| Command | Writes |
|---|---|
| `make flash-all` | everything, for a new board |
| `make flash` | the bootloader, partition table, loader and kernel; files stay |
| `make flash-fs` | the filesystem's image: **replaces every file on the board** |
| `make flash-ota` | the kernel, over the network |
| `make monitor` | nothing: attaches to the console without a reset |
| `make test` | runs the test suite on the board ([tests/README.md](../tests/README.md)) |

The Makefile finds the serial port, or takes `PORT=`. `idf.py flash` does not
work here: it would put the kernel in the loader's slot.

A new board lets nobody in over the network until its console has run
[`passwd esp`](USING.md#logging-in).

The filesystem's image holds the programs built from `apps/` and the libraries, and
grows to its partition at the first boot. The accounts, the settings in `/etc`, the
home directories and the SSH host keys are made on the board.

## Updating a board

`make flash-ota` builds, copies the kernel over SSH, reboots the board and waits for
it. It takes the address from `.espix/hosts`
([tools/README.md](../tools/README.md#espixhosts-lan-addresses)) or `ESPIX_HOST=`,
and prefers a cable to WiFi. `ESPIX_NO_REBOOT=1` stops once the kernel is queued.
It and the tests log in as `esp` with the password in `ESPIX_PASS`, or `espix` without one.

A new program needs neither: `scp` it into `/bin`. [OTA.md](OTA.md) has how updates
and releases work.

## S3 modules

Releases are for the **N16R8**: 16 MB of flash, 8 MB of octal PSRAM. Another module
takes a build of its own:

| Board file | Module | Flash | PSRAM | `/` |
|---|---|---|---|---|
| none, the default | N16R8 | 16 MB | 8 MB octal | 12 MB |
| [esp32s3-n8r8](../boards/esp32s3-n8r8.conf) | N8R8 | 8 MB | 8 MB octal | 4 MB |
| [esp32s3-n8r2](../boards/esp32s3-n8r2.conf) | N8R2 | 8 MB | 2 MB quad | 4 MB |
| [esp32s3-n32r16](../boards/esp32s3-n32r16.conf) | N32R16V | 32 MB octal | 16 MB octal | 28 MB |

Only the first has run on a board; the 8 MB ones have started in QEMU. If you have
another, please [report](https://github.com/RoanBrand/espix/issues) how it went.

**An N8R8 can take a release as it is**: `espix-s3-full.bin` from the
[releases](https://github.com/RoanBrand/espix/releases), told the size of the flash
(`pip install esptool`):

```bash
esptool --chip esp32s3 write-flash --flash-size 8MB 0 espix-s3-full.bin
```

To build for a module:

1. Get [ESP-IDF](#esp-idf) and espix:

   ```bash
   git clone https://github.com/RoanBrand/espix && cd espix
   ```

2. Choose the target and the board, and build. Without a name, `board` lists them:

   ```bash
   tools/espix target s3
   tools/espix board esp32s3-n32r16
   make build
   ```

3. Connect the board, write everything to it and watch it start. `PORT=` names the
   port if there are several:

   ```bash
   make flash-all
   make monitor-reset
   ```

4. At the console, set a password (`passwd esp`), then look at what it found:
   `free` for the PSRAM, `df` for the size of `/`. A report wants those two, and the
   console from the reset on if it did not come up.

To go back to the default: `tools/espix board default`.

**What a board file sets.** The kernel and everything before it are in the first
4 MB on every module, so the tables in [partitions/](../partitions) differ only in the
size of `storage`, which is `/`.

| Option | |
|---|---|
| `CONFIG_ESPTOOLPY_FLASHSIZE_<n>MB` | the flash's size; IDF does not start on a smaller chip |
| `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME` | the table for that size |
| `CONFIG_ESPTOOLPY_OCT_FLASH` | octal flash, as on the N32R16V; without it only 16 MB can be used |
| `CONFIG_SPIRAM_MODE_OCT` or `_QUAD` | how the PSRAM is wired; its size is found at the start |
| `CONFIG_SPIRAM_XIP_FROM_PSRAM` | off for 2 MB of PSRAM, where the kernel's copy does not fit |
| `CONFIG_ESPIX_PSRAM_MB` | the PSRAM's size, in the board's name for updates |

It only seeds a new `sdkconfig`, so choose it with `tools/espix board` or in the menu.
For a module that is not listed, copy the nearest file to `boards/esp32s3-<name>.conf`.

- **8 MB of flash** has no room for a second kernel beside the programs: update over the
  cable, with `make flash`.
- **4 MB of flash** does not work yet. The kernel's slot ends at 4 MB, so such a board
  would have no filesystem in flash and keep `/` in memory
  ([ROADMAP](ROADMAP.md#platform)).

The S31 needs no board file: it reads its PSRAM's size when it starts. Its build is
for 16 MB of flash.

## After changing ESP-IDF versions

`make clean`, for each target. It removes the target's build and `sdkconfig`, and
those of the programs in `apps/`, which are projects of their own. Otherwise the
build stops with `python ... is currently active while the project was configured
with ...`.

## When something crashes

The next boot says what crashed, on the console and in `dmesg`.

| Command | |
|---|---|
| `coredump` | on the board: reads the stored dump |
| `make coredump` | decodes it over the cable, with the symbols |
| `sudo kstack <pid>` | on the board: the code addresses on a stuck task's stack, for `addr2line -e build-<target>/espix.elf` |
| `sudo crash` | on the board: crashes the kernel on purpose |

[ARCHITECTURE.md](ARCHITECTURE.md#crashes) has what survives which fault, and
[PROFILING.md](PROFILING.md) how to find where time goes.
