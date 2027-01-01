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

`flash-all` and `flash-fs` do nothing for a target that is named in `.espix/protect`, one a line: for a board
whose files you want to keep.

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

There are two releases for the S3, and each finds the size of the flash by itself:

| Release | Board | `/` on 4 / 8 / 16 MB of flash |
|---|---|---|
| `s3` | 8 MB of octal PSRAM (R8), 8 MB of flash or more | - / 4 / 12 MB |
| `s3-nopsram` | any other, [without PSRAM](#without-psram) or with 2 MB, 4 MB of flash or more | 1.6 / 5.6 / 13.6 MB |

Three more can be built, from the board files in [boards/](../boards). None has run on a
board yet; if you have one, please [report](https://github.com/RoanBrand/espix/issues) how it
went.

| Board file | Module | Flash | PSRAM |
|---|---|---|---|
| [esp32s3-n8r8](../boards/esp32s3-n8r8.conf) | N8R8 | 8 MB | 8 MB octal |
| [esp32s3-n8r2](../boards/esp32s3-n8r2.conf) | N8R2 | 8 MB | 2 MB quad |
| [esp32s3-n32r16](../boards/esp32s3-n32r16.conf) | N32R16V | 32 MB octal | 16 MB octal |

To build for a board, any of them:

1. Get [ESP-IDF](#esp-idf) and espix:

   ```bash
   git clone https://github.com/RoanBrand/espix && cd espix
   ```

2. Choose the target and the board, and build. Without a name, `board` lists them:

   ```bash
   tools/espix target s3
   tools/espix board esp32s3-nopsram
   make build
   ```

3. Connect the board, write everything to it and watch it start. `PORT=` names the
   port if there are several:

   ```bash
   make flash-all
   make monitor-reset
   ```

4. At the console, set a password (`passwd esp`), then look at what it found:
   `free` for the memory, `df` for the size of `/`. A report wants those two, and the
   console from the reset on if it did not come up.

To go back to the default: `tools/espix board default`. Each board has its own
`sdkconfig.<board>` and `build-<board>/`, so switching rebuilds nothing, and
`ESPIX_BOARD=<board>` or `make BOARD=<board>` chooses one for a single run. For a module that is
not listed, copy the nearest file to `boards/esp32s3-<name>.conf`.

| Option | |
|---|---|
| `CONFIG_ESPTOOLPY_FLASHSIZE_<n>MB` | the flash's size, for the bootloader; IDF does not start on a smaller chip. `esptool --flash-size detect` changes it in a finished image |
| `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME` | the layout, for the smallest flash: [the loader](OTA.md#the-partition-table-and-the-flash-size) extends it |
| `CONFIG_ESPTOOLPY_OCT_FLASH` | octal flash, as on the N32R16V; without it IDF maps only its first 16 MB, which hold the kernel |
| `CONFIG_SPIRAM_MODE_OCT` or `_QUAD` | how the PSRAM is wired; its size is found at the start |
| `CONFIG_SPIRAM_XIP_FROM_PSRAM` | off for 2 MB of PSRAM, where the kernel's copy does not fit |
| `CONFIG_ESPIX_PSRAM_MB` | the PSRAM's size, in the board's name for updates |

**On the smallest flash, 8 MB with PSRAM and 4 MB without**, `/` may have no room for a copy of
the running kernel beside a new one. `upgrade` says so and goes on without the copy: a new kernel that
does not start then needs a flash over USB, which keeps the files ("Update, keep my files" on
[the installer's page](https://roanbrand.github.io/espix/), or `make flash`).

The S31 needs no board file: it reads its PSRAM's size when it starts. Its build is
for 16 MB of flash.

### Without PSRAM

[esp32s3-nopsram](../boards/esp32s3-nopsram.conf) has only the chip's own memory.

| It has | It leaves out |
|---|---|
| SSH, `scp` and SFTP; the shell and its commands | the desktop, VNC, pictures, sound |
| WiFi, as a client and an access point; NAT, mDNS, the VPN server | USB disks and keyboards, ext4 |
| accounts, services, timers, `upgrade` | the SMB and NFS servers |
| programs of up to about 40 KB | larger ones, such as htop and Tailscale |

| Memory | |
|---|---|
| for everything, once the kernel runs | 329 KB |
| free, with WiFi up and nobody logged in | about 170 KB |
| a login, or a command over SSH | 36 KB |
| `scp`, on top of its login | 25 KB |
| `upgrade --check`, or another transfer over HTTPS | 35 KB |
| the VPN server | 32 KB |
| a program | its size, and once more while it loads, and 8 KB of stack |

| Flash | 4 MB | 8 MB | 16 MB |
|---|---|---|---|
| kernel slot, for a kernel of 1.7 MB | 2 MB | 2 MB | 2 MB |
| `/` | 1.6 MB | 5.6 MB | 13.6 MB |
| free on it, a copy of the kernel in `/boot` aside | 1.4 MB, without one | 3.7 MB | 11.7 MB |
| an update needs, until it is installed | 1.2 MB | 1.2 MB | 1.2 MB |

| At most | | with PSRAM |
|---|---|---|
| SSH connections | 3 | 8 |
| processes; their threads | 16; 16 | 32; 32 |
| sockets | 16 | 40 |
| a command line | 1023 characters | 4095 |
| the kernel's log | 48 lines | 256 |

- **What does not fit is refused**, a connection or a program, and the board goes on.
- **`scp` over WiFi** writes 70 KB/s to the board's flash and reads 420 KB/s from it.
- **The kernel runs from flash**, which cannot be read while it is written. So everything stops
  for a moment at each write.
- **Programs are the same files** as on the other S3 boards. Their libc is in this kernel's
  image, since `/lib/libc.so` does not fit in memory (`CONFIG_ESPIX_LIBC_BUILTIN`). Libraries of
  their own cannot be loaded.
- **The console is on both ports**, the UART and the chip's own USB: some boards have only the
  second.
- Tables and buffers have a size for each kind of board, side by side: `ESPIX_SIZE()` in
  [espix_mem.h](../components/espix_kernel/include/espix_mem.h).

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
