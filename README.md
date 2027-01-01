<div align="center">

# espix

**A small Unix-like operating system for the ESP32.**

A real shell, real processes, a desktop, and your own programs,<br>
on a microcontroller the size of a postage stamp.

[Get started](#get-started) · [Features](#features) · [Hardware](#hardware) · [FAQ](#faq) · [Releases](https://github.com/RoanBrand/espix/releases/latest) · [Sponsor](#sponsor)

</div>

<table align="center">
  <tr>
    <td width="50%"><img src="https://github.com/user-attachments/assets/457b6049-acb2-4080-8ad2-40222d47d782" alt="espix login greeting" width="100%"></td>
    <td width="50%"><img src="https://github.com/user-attachments/assets/9d68036e-e244-4c0e-b438-5796b72993e9" alt="espix htop" width="100%"></td>
  </tr>
  <tr>
    <td width="50%"><video src="https://github.com/user-attachments/assets/bca1a9dd-1f9b-485f-828a-16ea80f6fcef"></video></td>
    <td width="50%"><video src="https://github.com/user-attachments/assets/0d29384d-b44a-4fc5-8c46-e333b48fac86"></video></td>
  </tr>
</table>

Flash a board, join your WiFi and `ssh` in. Plug in a USB disk and share it with the house.
Open a VNC viewer and there is a desktop with windows. Copy a program over with `scp` and
run it. Turn on [Tailscale](https://tailscale.com), and all of that is there from anywhere,
with no port open on your router.

**It runs Linux software.** Programs are ordinary C, with Linux's own system calls
underneath. Recompile one from source for espix, and if it fits in a few megabytes it has a
good chance. That is how htop, BusyBox, SQLite, the Mosquitto MQTT broker, MicroPython and Doom
got here. Write your own in C, [Python](apps/micropython/README.md) or, on the S31,
[Go](apps/tinygo/README.md).

## What will you build?

Many jobs a Raspberry Pi does at home are small enough for a chip like this.

<table>
  <tr>
    <td width="50%" valign="top"><img src="docs/images/s3-hub.svg" alt="An ESP32-S3 with a small USB hub, a USB stick and a phone charger" width="100%"><br><b>A pocket server.</b> An S3, a small USB hub, a stick and a phone charger.</td>
    <td width="50%" valign="top"><img src="docs/images/s31-nas.svg" alt="An ESP32-S31-Function-CoreBoard-1 with an Ethernet cable to a router and a large USB drive" width="100%"><br><b>A home NAS.</b> An S31 on the router, with a big USB drive.</td>
  </tr>
  <tr>
    <td width="50%" valign="top"><img src="docs/images/p4-pc.svg" alt="Planned: an ESP32-P4-PC with a monitor, speakers, a keyboard and a mouse" width="100%"><br><b>A desktop PC</b> <i>(planned)</i>. A P4 on your monitor or TV.</td>
    <td width="50%" valign="top"><img src="docs/images/p4-touch.svg" alt="Planned: an ESP32-P4 board with its own touchscreen, a keyboard and a mouse" width="100%"><br><b>A touch panel</b> <i>(planned)</i>. A P4 with a screen of its own.</td>
  </tr>
</table>

- **The way home**: a node of your Tailscale network, always on, through which your phone or
  laptop reaches everything at home, or the internet as if from there. Or a WireGuard server of
  your own.
- **Router**: an access point and NAT.
- **Smart home hub**: an MQTT broker, and on the S31 a Thread border router.
- **Jukebox**: your music on a Bluetooth speaker.
- **A small computer**: a desktop with windows and apps. For now its screen is a VNC viewer on
  your laptop, tablet or phone; monitors and touchscreens come with the P4.

## Features

| | |
|---|---|
| **Programs** | Processes, threads, signals, pipes and sockets, as on Linux. On the S31 each program has memory of its own, with `fork` and `mmap` |
| **Desktop** | Windows, a taskbar and a start menu, with a terminal, files, photos, music, video and settings. [How drawing works](docs/GRAPHICS.md) |
| **Your own apps** | From the shell, or graphical with LVGL or SDL2, in a window or full screen |
| **Packages** | `sudo pkg install micropython`, and it is there. BusyBox, MicroPython and SQLite so far, and [yours](https://github.com/RoanBrand/espix-packages#adding-a-program) |
| **Languages** | C, Python 3 with [MicroPython](apps/micropython/README.md), and Go with [TinyGo](apps/tinygo/README.md) on the S31, compiled on your computer |
| **Screen** | Any VNC viewer, with its keyboard and mouse. Screens attached to the board are planned: HDMI, touchscreens, and small SPI and RGB panels |
| **USB** | Keyboards, mice, sticks, hard disks and hubs |
| **Disks** | FAT, exFAT and ext4, with files over 4 GB and partitions over 2 TB |
| **Sharing** | SMB for Windows, macOS, Linux and Android; NFS; SFTP |
| **Network** | WiFi as a client and an access point, Ethernet, IPv6, NAT, bridging. Thread on the S31, [off by default](docs/THREAD.md) |
| **Remote access** | SSH with passwords or keys, and the desktop over VNC |
| **From outside** | [Tailscale](apps/tailscale/README.md), also as the way into your home network and as an exit node, and a WireGuard server |
| **Sound** | MP3 and WAV to a Bluetooth speaker or the board's own, a microphone, and a volume for each app (S31) |
| **Services** | systemd's unit files, timers, and restarts when something fails |
| **Updates** | `sudo upgrade` over the network, with a rollback when a new version does not start |

What works, row by row, is in [docs/POSIX.md](docs/POSIX.md).

## Hardware

| | **ESP32-S3** | **ESP32-S31** | **ESP32-P4** |
|---|---|---|---|
| Runs espix | **yes** | **yes** | planned |
| Processor | 2 × Xtensa, 240 MHz | 2 × RISC-V, 320 MHz | 2 × RISC-V, 400 MHz |
| Each program's memory | shared, as on Linux without an MMU | **its own**, by an MMU | to be explored |
| Network | WiFi 4 | **WiFi 6, Gigabit Ethernet**, Thread | 100M Ethernet; WiFi by a second chip |
| Bluetooth audio | no | **yes** | no |
| USB | 1.1 | **2.0** | **2.0**, and 1.1 |
| Screen | VNC; small SPI and RGB panels planned | VNC, with graphics hardware; RGB panels planned | **HDMI and MIPI touchscreens**, planned |

**What works today:**

- an S3 with 8 MB of PSRAM and 16 MB of flash, an **N16R8** module, which has every S3 feature;
- **any other S3 with 4 MB of flash or more**, without PSRAM too: SSH, files, WiFi, services
  and small programs, [without the desktop and USB disks](docs/DEVELOPING.md#without-psram);
- Espressif's **ESP32-S31-Function-CoreBoard-1**, which has it all.

**The aim is every ESP32 model**, one after the other. The P4 is next.

## Get started

**1. Flash it.** Connect the board by USB and open
**[roanbrand.github.io/espix](https://roanbrand.github.io/espix/)** in Chrome or Edge. The page
finds out what the board has, and installs the espix that fits it. This erases the board.

<details>
<summary>Or from the command line</summary>

Download from the [latest release](https://github.com/RoanBrand/espix/releases/latest)
`espix-s3-full.bin`, or `espix-s3-nopsram-full.bin` for an S3 with less than 8 MB of PSRAM, or
`espix-s31-full.bin`. For the S31, use `--chip esp32s31` without `--flash-size`.

```bash
pip install -U esptool esp-idf-monitor
PORT=/dev/ttyUSB0        # on macOS /dev/cu.usbserial-*, on Windows COM3
python -m esptool --chip esp32s3 -p $PORT -b 460800 --after no-reset write-flash --flash-size detect 0x0 espix-s3-full.bin
python -m esp_idf_monitor -p $PORT
```

</details>

**2. Set it up** in the console that opens. `passwd esp` chooses your password,
`wifi connect <ssid> <passphrase>` joins your WiFi, and `hostname` prints the board's name.

**3. Log in from your computer**: `ssh esp@<hostname>.local`, with that password.

**4. Open the desktop**, on a board with PSRAM: `sudo systemctl enable --now desktop` starts it, and its VNC server
with it, now and at every boot. Point a VNC viewer at `<hostname>.local`;
`sudo vnc password` shows the password it asks for.

**5. Reach it from anywhere**, if you use Tailscale: `sudo systemctl enable --now tailscaled`, then
`sudo tailscale up` prints a link to log in with.

Try `htop` or `help` next, or `sudo pkg update` and `pkg search` for [more programs](docs/PACKAGES.md).
[docs/USING.md](docs/USING.md) has file sharing, keys and the VPN.

### Build it yourself

With [ESP-IDF v6.1.1](docs/DEVELOPING.md#esp-idf) installed, in a clone of this repository:

```bash
make menu          # choose the board
make flash-all     # build and flash: this replaces the board's files
```

[docs/DEVELOPING.md](docs/DEVELOPING.md) has the rest, and [apps/](apps/README.md) how to write
or port a program: compile it with `espix-cc`, `scp` it over, run it.

## What comes next

- **The ESP32-P4**: a desktop on real monitors, TVs and touchscreens.
- **More packages**, and an app centre on the desktop.
- **A web browser and more games** on the desktop, and WebAssembly apps.
- **And**: Arduino sketches as apps, a firewall, cameras, game controllers, and USB devices over
  the network.
- **More chips**: in time, every ESP32 model.

The [roadmap](docs/ROADMAP.md) has it all. Two boards would open the most doors:

| Wanted hardware | Why |
|---|---|
| [Olimex ESP32-P4-PC](https://github.com/OLIMEX/ESP32-P4-PC) | It has HDMI: espix on monitors and TVs, as a small PC |
| [Waveshare ESP32-P4-Module-DEV-KIT](https://docs.waveshare.com/ESP32-P4-Module-DEV-KIT) | It has a Raspberry Pi style header, to try HATs on, and a kit with a 10.1" touchscreen |

## FAQ

**Is it Linux?** No. The kernel is espix's own, on Espressif's ESP-IDF and FreeRTOS. It answers
Linux's system calls, so Linux programs can be built for it.

**Will my program run?** If you have its source, it fits in memory, and it does not need
what is [not there yet](docs/POSIX.md). Programs built for a PC or a Raspberry Pi do not
run as they are.

**Can it replace my Raspberry Pi?** For small jobs that are always on, often. Not for a web browser.

**Why not Linux itself?** People have done that, and it is impressive. espix stays on
ESP-IDF, so WiFi, Bluetooth, USB and the graphics hardware come with it, and it also runs on
chips without an MMU. [More on that](docs/ARCHITECTURE.md#beside-linux-on-the-same-chips).

**Can I put it on the internet?** Not directly, yet: there is no firewall yet, and the SSH
server has not been audited. Reach it from outside through [Tailscale](docs/USING.md#tailscale),
with no port open, or through its own WireGuard VPN, with
[one port forwarded](docs/USING.md#a-vpn-server) on your router.

**Is it finished?** No, it is young and moves fast: see the [known issues](docs/KNOWN-ISSUES.md).

## Join in

Ideas, bug reports and "it runs on my board" are all welcome as
[issues](https://github.com/RoanBrand/espix/issues). Code too: the
[architecture](docs/ARCHITECTURE.md), the [roadmap](docs/ROADMAP.md) and the
[tests](tests/README.md) are good places to begin. If an AI agent helps you, [AGENTS.md](AGENTS.md)
is for it. A star helps others find espix.

### Sponsor

Sponsorship buys boards and time, the two boards above first. A board itself is welcome too.

[GitHub Sponsors](https://github.com/sponsors/RoanBrand) is the place for it.

## License

[MIT](LICENSE). Libraries and bundled programs keep [their own licences](docs/THIRD-PARTY.md).

## Acknowledgements

- Espressif's [ESP-IDF](https://github.com/espressif/esp-idf), and FreeRTOS
- [annoyedmilk/esp32-s31-linux](https://github.com/annoyedmilk/esp32-s31-linux),
  [GrieferPig/esp32-s31-p4-linux](https://github.com/GrieferPig/esp32-s31-p4-linux) and
  [paulneja/Waiti-Linux](https://github.com/paulneja/Waiti-Linux): Linux on these chips
- [Apache NuttX](https://nuttx.apache.org/): prior art for nearly all of this, and the first
  stop for anyone who does not need ESP-IDF
