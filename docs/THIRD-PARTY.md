# What espix is built from

espix's own code is MIT ([LICENSE](../LICENSE)). The parts it is built with keep
their own licences, and the ones linked into a firmware apply to that firmware too.
If you ship a product with espix in it, this is the page to read. It is a guide,
not legal advice: each part's own licence text decides.

- [In the firmware](#in-the-firmware)
- [Programs and libraries on the filesystem](#programs-and-libraries-on-the-filesystem)
- [Where they come from](#where-they-come-from)
- [Changes espix makes to them](#changes-espix-makes-to-them)

## In the firmware

| Part | For | Licence |
|---|---|---|
| [ESP-IDF](https://github.com/espressif/esp-idf), with FreeRTOS, lwIP, Mbed TLS and picolibc | the platform | Apache-2.0, and [others by part](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/COPYRIGHT.html) |
| [libsmb2](https://github.com/sahlberg/libsmb2) | SMB server | **LGPL-2.1-or-later** |
| `espressif/esp_audio_codec`, `esp_asrc`, `esp_audio_effects`, `gmf_fft` | sound | **Espressif Modified MIT**: only on Espressif's chips |
| `espressif/elf_loader`, `esp_linenoise`, `esp_tinyusb`, `usb`, `usb_host_msc`, `usb_host_hid`, `esp_ext_part_tables`, `esp_codec_dev`, `mdns`, `qrcode` | apps, console, USB, disks, names | Apache-2.0 |
| [micro-mp3](https://github.com/esphome-libs/micro-mp3) | MP3 | Apache-2.0 |
| [littlefs](https://github.com/littlefs-project/littlefs), by [esp_littlefs](https://github.com/joltwallet/esp_littlefs) | `/` | BSD-3-Clause, MIT |
| [lwext4](https://github.com/gkostka/lwext4), by [esp_lwext4](https://github.com/huming2207/esp_lwext4) | ext2, 3 and 4 | BSD-3-Clause; its extents are the port's own, MIT |
| [WireGuard for lwIP](https://github.com/smartalock/wireguard-lwip) | VPN | BSD-3-Clause |
| [Monocypher](https://monocypher.org) | SSH's keys, the VPN's ciphers, and the signatures of packages | BSD-2-Clause or CC0 |
| [LVGL](https://lvgl.io) | desktop | MIT |
| [libvterm](https://www.leonerd.org.uk/code/libvterm/) | the desktop's terminal | MIT |
| Inter, DejaVu Sans Mono, Terminus, Font Awesome, Lucide | fonts and icons | [one by one](../components/espix_lvgl/fonts/LICENSES.md) |
| [font8x8](https://github.com/dhepper/font8x8) | the console's font | public domain |

`CONFIG_ESPIX_AUDIO=n` and `CONFIG_ESPIX_DESKTOP=n` leave those two out. lwext4 has two
GPL files, `ext4_extent.c` and `ext4_xattr.c`; neither is built, unless
`CONFIG_LWEXT4_EXTENTS_UPSTREAM` asks for the first.

## Programs and libraries on the filesystem

Each is a file of its own on the board, under its own licence.

| Part | Licence |
|---|---|
| `htop`, with ncurses | GPL-2.0-or-later, MIT-X11 |
| `doom`, from [doomgeneric](https://github.com/ozkl/doomgeneric) | GPL-2.0-or-later |
| `mosquitto` | EPL-2.0 or BSD-3-Clause |
| `tailscale` and `tailscaled`, from [tailscale-embedded](https://github.com/mlevit/tailscale-embedded), with Mbed TLS, Monocypher, TweetNaCl, zstd and cJSON | MIT and BSD-3-Clause ([its notices](https://github.com/mlevit/tailscale-embedded/blob/main/NOTICE)); Apache-2.0, BSD-2-Clause, public domain, BSD-3-Clause, MIT |
| SDL2, SDL2_mixer, SDL2_net | zlib |
| `libc.so`: picolibc, and on the S31 parts of LLVM's compiler-rt | [BSD and others by file](https://github.com/espressif/picolibc/blob/esp-1.8.6/COPYING.picolibc), Apache-2.0 with LLVM's exception |
| `sqlite`, as a [package](PACKAGES.md) | public domain |
| `busybox`, as a package | GPL-2.0-only |
| `micropython`, as a package | MIT |

The [browser installer](https://roanbrand.github.io/espix/) uses
[esptool-js](https://github.com/espressif/esptool-js) (Apache-2.0) and
[xterm.js](https://github.com/xtermjs/xterm.js) (MIT).

Doom's levels are not part of espix: the board downloads id Software's shareware
file when Doom first starts.

## Where they come from

Nothing large is copied into this repository; the fonts are, as generated C. The
build downloads the rest at fixed versions: ESP-IDF's components by
`dependencies.lock.<target>`, others by a commit or a checksum into `external/`, and
each program's source by the `fetch-*.sh` in its folder under [apps/](../apps/).

## Changes espix makes to them

Some parts need a fix or an addition, which `tools/patch-*.py` and the `.patch` files
in `tools/` and `components/*/patches/` hold. The build applies them each time it
configures, and stops if one no longer fits. [tools/README.md](../tools/README.md) has
what they do, and [UPSTREAM.md](UPSTREAM.md) why each is needed and what would let it
go.

**Some of them change the ESP-IDF checkout itself**, because FatFs, lwIP, the VFS and
the RISC-V trap code are part of it. They add to what is there, but an IDF that other
projects build with is worth a copy of its own.
