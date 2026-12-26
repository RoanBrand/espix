<table align="center">
  <tr>
    <td width="50%">
      <img src="https://github.com/user-attachments/assets/457b6049-acb2-4080-8ad2-40222d47d782" alt="espix login greeting" width="100%">
    </td>
    <td width="50%">
      <img src="https://github.com/user-attachments/assets/9d68036e-e244-4c0e-b438-5796b72993e9" alt="espix htop" width="100%">
    </td>
  </tr>

  <tr>
    <td width="50%">
      <video src="https://github.com/user-attachments/assets/bca1a9dd-1f9b-485f-828a-16ea80f6fcef"></video>
    </td>
    <td width="50%">
      <video src="https://github.com/user-attachments/assets/0d29384d-b44a-4fc5-8c46-e333b48fac86"></video>
    </td>
  </tr>
</table>

# espix

A Unix/Linux(-like) kernel/runtime environment for ESP32, on top of the ESP-IDF.

Replace Raspberry Pi for smaller use cases, that can fit in memory.
With a familiar, linux-like environment. A real shell, filesystem, networking, and the
ability to cross-compile a native app on a PC and load it at runtime — while
leaving enough flash and RAM for those apps to do something. It is deliberately
not a Linux-compatible kernel; the target is closer to a nommu-Linux-style
environment purpose-built for ESP-IDF.

Design notes and the reasoning behind the structure are in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). What is not done yet lives beside
it: [ROADMAP.md](docs/ROADMAP.md) for work espix might take on,
[KNOWN-ISSUES.md](docs/KNOWN-ISSUES.md) for what is wrong today, and
[UPSTREAM.md](docs/UPSTREAM.md) for defects that belong to ESP-IDF.
ARCHITECTURE.md also has the platform rules: where ESP32 and ESP-IDF differ
from what a POSIX or FreeRTOS habit expects.

## Features
- USB hosting: Mass storage devices, hubs, keyboard, mouse.
- Networking:
  - IP routing, NAT, bridging. Firewall planned.
  - With wifi, eth, USB-NCM, and virtual interfaces.
  - File sharing via SMBv2/3 and NFSv3.
  - Wireguard server (PiVPN shaped), and client.
  - Thread Border Router (S31)
- File systems:
  - VFAT, exFAT, ext4 (via lwext4) for USB disks, LittleFS for `/` on internal flash.
  - MBR and GPT partition tables.
  - \>4GB files, and \>2TB partitions. (exFAT & ext4)
- Graphical desktop, on LVGL:
  - Windows with dragging, min/max/close, a taskbar, start menu and clock, on espix's own compositor.
  - Terminal (xterm-compatible, by libvterm), files, photos (jpeg), music, video (mjpeg/avi), settings.
  - Third-party LVGL apps as standalone desktop window apps, or fullscreen.
  - Accelerated with PPA/2D-DMA/JPEG hardware, where present (only P4/S31)
- Remote desktop with VNC(RFB):
  - Access desktop or console, remotely.
  - Showcase desktop, and gfx things, without an actual screen.
- Audio:
  - Play mp3 or wav files.
  - Stream to BT speakers or headphones, or the onboard ES8311 speaker (S31).
  - Record from the onboard microphone; pipe a source to a sink.
  - Mix several apps into one output, with per-app volume.
  - Planned:
    - Per-stream sink selection.
    - More sinks: BLE Audio, dac/amps on the Korvo board, i2s in/out through gpio, etc.
    - More sources: HTTP/Icecast, UPnP/DLNA.

Use cases:
- Router, NAS, Audio streaming/server, "nano" server/PC.

## Targets

| | **S3** — verified | **P4** — planned | **S31** — verified |
|---|---|---|---|
| ISA | Xtensa | RISC-V | RISC-V |
| MMU | - | simple: address translation and RISC-V PMP | compliant **Sv32 MMU** |
| Process isolation | guardrail only | fault isolation between tasks, to confirm | **planned**, `fork()`-shaped |
| USB | 1x USB1.1 | 1x USB1.1 / 1x **USB2.0** | 1x **USB2.0** |
| Radio | WiFi 4 / BLE 5.0 | - | WiFi **6** / BT **Classic** / BT 5.4 LE / IEEE 802.15.4 |
| Ethernet | — | 100M | **1000M** |
| Display | parallel RGB and i8080 (`LCD_CAM`) | **MIPI DSI (1080p/30)**, RGB, i8080 and PARLIO | RGB, i8080 and PARLIO; **no** MIPI (**weaker than P4**) |
| Runs today | **yes** | no | **yes** |

The MMU rows rest on what is written down in [Targets](#targets),
which is also where the one build option hardware decides today is explained.

*The Unix surface, row by row, with what is deliberate and what is **no** —
[docs/POSIX.md](docs/POSIX.md).*

## Long list

<sub>Run on ESP32-S3N16R8 and ESP32-S31 (WROOM-3) with ESP-IDF v6.1.1; the ESP32-P4 is planned</sub>

| Category | | | |
|---|---|---|---|
| Storage | LittleFS mounted as the real `/` | **yes** | survives reboot and a firmware reflash |
| Storage | USB host: enumerate, identify, read the partition table (MBR and GPT) | **yes** | `lsusb`, `lsblk`, `blkid`; four device slots, for a hub |
| Storage | Mount a FAT volume into the namespace | **yes** | through espix's own VFS, so the permission check applies |
| Storage | `/etc/fstab`, applied on attach | **yes** | device column takes a name, a wildcard, or `LABEL=`/`UUID=`/`PARTUUID=`; the options column takes `noauto`, `ro`, `uid=` and `gid=`, and an entry naming no owner mounts as `esp` |
| Storage | `mount -o uid=,gid=` | **yes** | root hands a volume to a user without giving them root |
| Storage | `mount -o ro` | **yes** | refused by FatFs at the block device, not by policy; `/etc/fstab` takes `ro` too |
| Storage | exFAT volumes | **yes** | on by default (`ESPIX_FS_EXFAT`, +7.0KB ROM, no static RAM); `FF_LBA64` and the 64-bit diskio fix come with it, so a volume past 2TiB is readable too |
| Storage | ext2/3/4 volumes | **yes** | read-only by default, writable with `mount -o rw`; a driver of espix's own, two mount slots. Writes go through the port's experimental extent implementation, and a volume without a journal cannot be mounted writable at all — see [KNOWN-ISSUES.md](docs/KNOWN-ISSUES.md) |
| Storage | A rootfs that will not mount | **yes** | left as it is, never formatted: `/` boots empty and read-only, no units start, and the serial console is root. Only a blank partition is formatted, on first boot |
| Storage | `mkfs`: make a filesystem | **partial** | `mkfs storage` makes an empty littlefs on the rootfs partition while it is not mounted; nothing else is ever formatted |
| Storage | `mount -o remount,ro\|rw /` | **yes** | a failed flash program or erase makes `/` read-only, as ext4's `errors=remount-ro`; `remount,rw` mounts it again from flash |
| Storage | Serve the stick over the network | **yes** | NFSv3: the portmapper, mountd and nfsd, statd so a client needs no lock option, and a write path (writable unless the export says `ro`); a Linux or macOS client mounts it with no options, a 500-entry listing is one directory walk, and 4 MiB copies at ~410 KB/s — [NFS.md](docs/NFS.md) |
| Storage | Serve files to Windows, macOS and Linux | **partial** | SMB 2.0.2 to 3.1.1 through [libsmb2](https://github.com/sahlberg/libsmb2)'s server engine, the files mapped onto the VFS: one share (`/home` by default). Any account may log in once `sudo smbpasswd -a esp` has given it a password for SMB, and its files are its own; `guest ok=yes` in `/etc/smb.conf` lets others in as `nobody`, or as the `guest account=`. The board shows up by itself in Finder and in Linux file managers (mDNS), and in Windows' Network folder (WS-Discovery). Windows 10 opens `\\<board>\home` from Explorer's credential dialog and Notepad and Photos read from it; Finder and `mount_smbfs` list, read, write and delete; a Linux desktop and `mount -t cifs` edit and save; a Samsung phone's My Files (SMB 2.1) browses and copies with the share in its address. Explorer, Finder and My Files list the shares at `\\<board>` (srvsvc and wkssvc on IPC$, from a small hand-written DCE/RPC responder). On by default, but not started until somebody has an SMB password |
| Programs | Run a native app: load, argv, exit status | **yes** | cross-compiled on a PC, copied over, run by name |
| Programs | An app's identity, filesystem and environment | **yes** | the published ABI: `getuid`, `open`/`stat`, `getenv` — an allowlist in `components/espix_proc/abi_*.c`, so a name espix does not publish stops an app loading rather than loading and answering ENOSYS |
| Programs | A root for one app — `confine` | **yes** | it cannot *name* a path outside |
| Programs | Serve a web UI or an API | **planned** | an app behind `confine`, serving out of its own view of the filesystem |
| Programs | USB keyboard and mouse | **yes** | boot-protocol HID on the host port, decoded to X11 keysyms and fed to the same input path a viewer's events use; a keyboard and a wireless receiver's mouse both verified — [USB-HOST.md](docs/USB-HOST.md) |
| Programs | A game as an app | **partial** | `apps/doom` runs the shareware's levels, launched from a desktop icon, keyboard and mouse, with its WAD fetched on the first launch instead of shipped; its memory is a region of its own now and comes back on exit or kill. The frame rate is the RFB encoder's (hextile on game imagery is ~50x its desktop cost), not the engine's, and the showcase target has moved to Quake 2 — which builds, loads and runs to the map, then meets the PSRAM wall — [ROADMAP.md](docs/ROADMAP.md#apps-and-ports) |
| Programs | Fetching a file over HTTP(S) | **yes** | `fetch <url> <path>`, sharing `upgrade`'s HTTP and TLS stack and certificate bundle; checks room first and says where to get some back. An app declares its data in `/etc/apps/<name>.conf` and the launcher — desktop icon or command line — fetches anything missing before it starts, so no program holds a network handle of its own |
| Programs | Arduino sketches as apps | **partial** | `apps/neopixel` is a sketch with an app-side shim; a runtime shared by every sketch, and an Arduino IDE board that deploys over `scp`, are in [ROADMAP.md](docs/ROADMAP.md#apps-and-ports) |
| Shell | Serial console and SSH, same commands | **yes** | 89 commands |
| System | Services and timers that outlive a login | **yes** | unit files in systemd's format in `/etc/systemd/system`, and `systemctl` to run them: ordering and requirements, restarts that back off, stop timeouts, `User=` and `Environment=`, timers, and safe mode after a crash. `sshd`, `smbd` (once it has a user) and the update check are on by default; `nfsd`, `vpn`, `vnc` and `desktop` are a `systemctl enable` away — [SERVICES.md](docs/SERVICES.md) |
| System | `reboot`, `poweroff` | **yes** | one sequence for both: the services stop in order, every other process is signalled and waited for, every volume is flushed and unmounted, and then the reset. `poweroff` is deep sleep with a 10-minute timer, because the chip cannot cut its own power; both are root only — [POSIX.md](docs/POSIX.md#processes) |
| Networking | WiFi, DHCP, NTP | **yes** | comes up as `wlan0`, reconnects on boot |
| Networking | WiFi access point | **yes** | `wifi ap start` brings up `wlan1` beside the station and NATs clients out the uplink; one radio, one AP, shared channel |
| Networking | SSH server, `scp`/`sftp` | **yes** | by password or public key; permission-checked like the shell |
| Networking | SSH port forwarding, `ssh -L` | **yes** | `direct-tcpip`, so `ssh -N -L 5900:127.0.0.1:5900 esp@<board>` reaches a service on the board over an encrypted, authenticated connection; destinations default to the device itself, and `ssh -R` is not implemented |
| Networking | mDNS/DNS-SD: <hostname>.local | **yes** | advertises the hostname and what runs (`_ssh`, `_sftp-ssh`, `_smb`), so ssh esp@esp32s31-d0762a.local works without knowing the address; on by default like a Raspberry Pi image, and enabled=no in /etc/mdns.conf turns the announcement off without a rebuild (CONFIG_ESPIX_MDNS=n leaves it out of the image) |
| Networking | WireGuard VPN server | **yes** | the lwip port as a server for the house: `vpn setup` then `up`/`down`/`status`, peers added by name with a QR code for a phone, clients reach the LAN and the internet through `wg0`, `vpn dns router` hands them the home resolver, and a `vpn` unit brings it all back at boot |
| Networking | USB-NCM | **yes** | device role: an Ethernet adapter with no WiFi at all |
| Networking | Ethernet | **yes** | `eth0` on the S31 (RGMII, DHCP, Ethernet-first route), verified on hardware; the S3 has no wired peripheral |
| Networking | IPv4 routing and NAT | **yes** | `nat on <dev>` masquerades an inside interface out the default route; `ESPIX_NET_ROUTER` is on by default |
| Networking | IPv6 | **yes** | every interface gets a link-local as it comes up; `ip -6 addr`, `ip -6 route`, `ip -br`, `host` (A and AAAA) and `ping -6` (any interface, `fe80::1%eth0` for a link-local) show and use it, and the Thread border router does NAT64 and DNS64 |
| Networking | Thread (802.15.4) on the S31 | **yes** | OpenThread runs inside the firmware on the native radio, no RCP and no daemon, with `thread0` beside `wlan0`/`eth0` and the `thread` command to drive it — [THREAD.md](docs/THREAD.md) |
| Networking | L2 bridging | **yes** | `bridge add <port>` then reboot: `br0` owns the address, ports have none; AP↔Ethernet, never a station (802.11 three-address frames) |
| Networking | DHCP server for the LAN | **partial** | the AP, `usb0` and a bridge in `addr=server` mode all serve; DNS is the uplink's resolver passed through, not a local one |
| Networking | Isolation and firewall | **planned** | NAT is not a firewall; guest zones and port-forwards are later |
| Faults | Interception and reporting | **yes** | an app's fault ends that app, in both modes and on both targets; a kernel fault is recorded for the next boot — [Crash handling](#crash-handling-and-isolation) |
| Faults | Watchdogs | **yes** | the panic names itself in `dmesg`, without the UART |
| Audio | Play an MP3 or WAV to a Bluetooth speaker | **yes** | S31 only: `bluetoothctl` pairs/connects the sink, then `play <file|url>` streams to it — a real 64 kbps stereo MP3 plays clean at ~16% of one core, ring full, no underruns; [AUDIO.md](docs/AUDIO.md) |
| Audio | Choose the SBC quality | **yes** | `bluetoothctl quality 0|1|2` (mono ≤35, joint stereo ≤35, joint stereo ≤52); q2 is the default and applies to the next connect |
| Audio | An I2S codec or the internal DAC | **yes** | the S31 coreboard's ES8311 over I2S/I2C both ways — the NS4150B amp out and the on-board mic in (`record`); the internal DAC is not wired up |
| Audio | Resampling, volume, mixing | **yes** | a mixer sums every stream into the one sink, with per-stream and master volume and mute; a stream forwards, asks the sink to adopt its rate, or converts at its own edge with `esp_asrc`; per-stream sink selection is still the gap — [ROADMAP](docs/ROADMAP.md#audio) |
| Display | A desktop, served over VNC | **yes** | `vnc start` puts an 800x600 RGB565 framebuffer on port 5900 and speaks RFB (RFC 6143), so any VNC client is the monitor — no panel needed; Hextile where a client offers it, ZRLE (deflated with the ROM's own compressor) for one that offers only that, and a picture's own JPEG through Tight; [DISPLAY.md](docs/DISPLAY.md) |
| Display | The clients people actually use | **yes** | RFB 3.3 and 3.7/3.8, plus VNC authentication for the ones that insist on a password: TigerVNC, RealVNC on Android and macOS Screen Sharing have each painted a full desktop |
| Display | Authentication | **partial** | VNC auth (DES) with a built-in default password, public on purpose; security type None is still offered to 3.7+ clients, so it is a compatibility mechanism rather than a security boundary — [DISPLAY.md](docs/DISPLAY.md) |
| Display | A cursor, and a keyboard round-trip | **yes** | the pointer drawn by the viewer where it offers RFB's Cursor pseudo-encoding, and into what is sent where it does not; input is one entry point, so a viewer and a local keyboard or mouse arrive the same way |
| Display | PPA and JPEG acceleration | **yes** | the reason the virtual screen exists: a fill/blit/scale path and a JPEG codec, each measured against the CPU path it replaces and kept, because the S3 has neither — [DISPLAY.md](docs/DISPLAY.md#what-it-costs) |
| Display | Dragging a window | **yes** | CopyRect plus the strips a motion uncovers, not the window again: a window of any size drags at about the desktop's 60 updates a second on both chips, under a viewer that draws its own pointer — [DISPLAY.md](docs/DISPLAY.md#what-it-costs) |
| Display | 2D-DMA for moves and colour conversion | **partial** | in use as the JPEG codec's own engine and colour converter, serialised with the PPA by one arbiter (`espix_dma2d.h`); rectangle moves still go to PPA SRM |
| Display | Testing a physical display | **planned** | parallel RGB or i8080 on any of the three; MIPI DSI is the P4's |
| Display | A window system | **yes** | each window an LVGL display drawing into its own surface, composited by espix: z-order, click to focus, title-bar drag as copies, minimise, maximise, fullscreen and close, with a taskbar, start menu and clock; `desktop ls` says what is where — [DISPLAY.md](docs/DISPLAY.md#the-desktop) |
| Display | Fitting a picture to a window | **yes** | `espix_surface_scale` — PPA SRM with the scale factors set, and a nearest-neighbour loop where there is no PPA at all, which is the S3 |
| Display | Playing a video | **partial** | MJPEG — raw, or inside an AVI whose 16-bit PCM plays with it; fullscreen, with controls that hide. The S31 runs 1280x720 at 23-24 fps, the S3 drops frames to keep real time, and an unobscured window goes out as the frame's own JPEG in a Tight rectangle (~26 updates/s). No inter-frame codec — [DISPLAY.md](docs/DISPLAY.md#known-limitations) |
| Display | A terminal you can work in | **yes** | the desktop's terminal runs a real shell session in libvterm: xterm's scroll regions, alternate screen, 256 and 24-bit colour and UTF-8, so htop and nano draw as they do over SSH; anti-aliased text, box drawing drawn exactly, scrollback by wheel, scrollbar or Shift+PgUp |
| Services | Scheduled work: a `cron` | **partial** | `.timer` units, by time since boot or since the last run — `autoupdate.timer` is one; calendar times, crontab syntax, per-user jobs and `at` are not there |

## Getting started

**Requires ESP-IDF v6.1.1**, the tag: espix is built and tested on it. The
`release/v6.1` branch past it is not, yet: at 1c8a2feb81 the S31's internal
heap runs out under the test suite's load, where v6.1.1 keeps 19 KB.

Older releases will not work: espix's SSH and password hashing are written
against PSA Crypto, which arrives with Mbed TLS 4.x in 6.1, and the v6.1 tag
cannot link the S31. `main/idf_component.yml` declares `idf: ">=6.1.1"`, so an
older one is refused with a single clear line rather than failing halfway
through a compile.

The classic install, if you have no IDF yet (the EIM installer works too):

```bash
git clone -b v6.1.1 --recursive https://github.com/espressif/esp-idf ~/esp/esp-idf
~/esp/esp-idf/install.sh esp32s3,esp32s31
```

Nothing needs sourcing afterwards: `tools/idf.sh` finds an IDF in
`~/.espressif/*/esp-idf`, `~/esp/esp-idf`, `~/esp/*/esp-idf`, `~/esp-idf*` or
`/opt/esp-idf`, or wherever `IDF_PATH` points, and activates it itself. Of two
at the same version it picks the one in a `release-<version>` directory. Build
through `make`, not a bare `idf.py`: that writes `build/` and `sdkconfig`, which
nothing here reads.

Choose a target once — `tools/espix` remembers it in `.espix/`, which the
Makefile and `tools/idf.sh` both read:

```bash
make menu                 # target, board, options, reset -- remembered
tools/espix target s3     # or s31, without the menu
```

Each target keeps its own `sdkconfig.<target>` and `build-<target>/`, so
switching is remember-and-build rather than a full reconfigure. `tools/espix
config` runs `idf.py menuconfig` for the selected target; `tools/espix reset`
drops its saved options and returns it to the defaults.

Then use the Makefile, which finds the SDK and the serial port itself and needs
nothing sourced first. (`make flash` writes the app by offset; `idf.py flash`
would put it in the loader's slot.)

```bash
make flash          # bootloader, table, loader and kernel -- rootfs untouched
make flash-fs       # the rootfs image -- REPLACES what is on the device
make flash-all      # both, in the order a first boot needs
make monitor        # attach without resetting
make test           # the test suite -- see tests/README.md
make release        # tag, build and publish one target's GitHub release
make release-all    # every target, one release with combined notes
make release-all PRERELEASE=1    # published, but not offered to boards
make release-promote             # that pre-release, unchanged, for every board
```

**Those write different things.** `make flash` writes the firmware -- the
bootloader, the partition table, the loader (`ota_0`) and the kernel (`ota_1`)
-- and leaves the filesystem alone. `make flash-fs` writes the rootfs: the apps
built out of `apps/`, in a small image the kernel grows to the whole partition
on first mount. espix creates the rest for itself on first boot — the directory
skeleton, `/etc/passwd`, `/etc/shadow`, `/etc/group`, `/etc/sudoers`,
`/etc/hostname`, your home directory and the SSH host key — so skipping
`make flash-fs` costs you `/bin`, not a working system.

There is no separate download or configure step. The first build fetches the
managed components at the versions pinned in `dependencies.lock.<target>` — it needs
network the first time — and generates `sdkconfig.<target>` from the
`sdkconfig.defaults*` files. No `menuconfig` required.

Boot prints kernel messages, then the greeting at the top of this README, with
`Network` reading `not connected` until you join one. `help` lists the
commands; `motd` reprints the greeting.

### Updating later

```bash
make flash                              # firmware only; leaves your files alone
make flash-fs                           # WARNING: replaces the whole rootfs
```

Keeping them separate is deliberate: reflashing firmware should not destroy what
is on the device.

#### Over the network, without the cable

The kernel is a file, not a slot: `upgrade` writes it to `/boot` and the loader
installs it on the next reboot. If it does not confirm itself, the bootloader
falls back to the loader, which restores the previous one. A release's programs
and libraries follow with a second `upgrade`, once its kernel runs.

From the device:

    upgrade --slots          # the app slots, their role and state, and /boot
    upgrade --check          # is there a newer release? (exit 100 means yes)
    sudo upgrade             # check, ask, then install
    sudo upgrade -y          # ...without asking
    sudo upgrade --file /tmp/espix.bin   # install from a file on /
    sudo upgrade <url>       # install from a URL

From the development machine, with no cable at all:

    make flash-ota           # build, push over SSH, reboot, wait for it back

It finds the board from the gitignored `.espix/hosts` (below), preferring a
live cable to WiFi, so the update goes over Ethernet when one is plugged in.
`ESPIX_HOST=1.2.3.4` skips the lookup and `ESPIX_NO_REBOOT=1` stops after
queueing it.

The update source is `ota.url` in `/etc/espix.conf`, defaulting to espix's GitHub
release page. A release publishes `espix-ota.json` (the manifest,
`tools/ota-manifest.sh`, with every target's entry merged by `tools/ota-merge.py`)
and the `espix-<model>-*` images and files (`s3`, `s31`). See [docs/OTA.md](docs/OTA.md).

**After changing ESP-IDF versions, clean twice.** `idf.py fullclean` covers the
firmware, but each project under `apps/` is a *separate* IDF project with its
own `build/` and `sdkconfig`, and they are not reached by it:

```bash
idf.py fullclean && rm -f sdkconfig
rm -rf apps/*/build apps/*/sdkconfig
```

Without the second line the app build fails with `'.../python/vX/venv/bin/python'
is currently active while the project was configured with '.../vY/...'`, which
names the problem but not where it lives. Both `sdkconfig` files are generated
from the tracked `sdkconfig.defaults*`, so deleting them loses nothing.

### S3 Board variants

The default targets an **N16R8** module and covers every flash size of that
PSRAM: the image is built for 16MB but flashed with the 8MB table, and the
loader writes the table for the chip it finds. Only PSRAM needs its own build,
and only the default has been run on hardware. Tested only on N16R8, others probably don't work yet.

| File | Module | Flash | PSRAM |
|---|---|---|---|
| *(none — the default)* | N16R8, N8R8 | 8-16MB | 8MB octal |
| [boards/esp32s3-n8r2.conf](boards/esp32s3-n8r2.conf) | N8R2 | 8MB | 2MB quad |
| [boards/esp32s3-n8.conf](boards/esp32s3-n8.conf) | N8 | 8MB | none |

Board files are S3-only, and selecting one only seeds a *new* `sdkconfig`, so
use the menu rather than editing it by hand:

```bash
tools/espix board esp32s3-n8r2   # `tools/espix board` lists them
make flash
make flash-fs
```

The S31 has no board file: one PSRAM mode, its size read at runtime, and the
loader provisions the table for the flash, so one build covers every module.

A board with **no PSRAM** builds and falls back to internal RAM, but WiFi, lwIP,
SSH and the app image then compete for ~343K instead of 8MB. Expect small apps
to work and larger ones to fail on allocation. Untested; reports welcome.

## Using it

### Joining a WiFi network

```
root:/# wifi connect <ssid> <passphrase>
```

That associates immediately *and* writes `/etc/wifi.conf`, so every later boot
reconnects on its own. `wifi status`, `wifi scan`, `ip addr` and `route` report
where it got to. The hostname is derived from the MAC — `esp32s3-cb5d74` — and
`hostname <name>` changes it.

### Logging in over SSH

`sshd` listens on port 22 from boot (`sshd.service`). Once `ip addr` shows an address:

```bash
ssh esp@esp32s3-cb5d74          # or the IP; .lan works if your router adds it
```

**The shipped account is `esp`, password `espix`**, and every login says so
until you change it with `passwd`, which asks for the new one. Passwords are stored
hashed, never in plaintext.

To log in with a key instead, add its public half to the account's
`authorized_keys`, as on any system (`ssh-copy-id` needs more of a shell than
espix has):

```bash
ssh esp@esp32s3-cb5d74 'mkdir -p .ssh; cat >> .ssh/authorized_keys' < ~/.ssh/id_ed25519.pub
```

Ed25519, ECDSA (nistp256) and RSA keys work. The file and the directories it is in
must be writable by nobody else. `/etc/ssh/sshd_config` understands two of OpenSSH's
settings: `PasswordAuthentication no` leaves only keys, and `PermitRootLogin`, by
default `prohibit-password`, says how root may log in.

The host's keys are generated on first boot and their fingerprints printed on the
serial console, so you can compare them against what your client shows:

```
sshkey: ssh-ed25519 host key SHA256:Sts8sx9+JuATlAMgo/iW1qYjBTbel+wXeXb7E2V2xhg
```

`exit` ends an SSH session and takes an optional status; on the console it
starts a fresh session instead, since there is no login to fall back to and a
device with no shell would be worse than useless.

### Copying files on and off

```bash
scp build/hello.app.elf esp@esp32s3-cb5d74:/bin/hello
scp esp@esp32s3-cb5d74:/etc/hostname .
sftp esp@esp32s3-cb5d74
```

This is how an app reaches the device — build it on a PC, copy it into `/bin`,
run it by name. No reflashing the filesystem. To build one, see
[tools/README.md](tools/README.md).

espix implements the SFTP subsystem that OpenSSH 9 and later use for `scp` by
default, so plain `scp` and graphical clients both work, with no `-O` needed. A
transfer is checked against the same permissions a shell login would face — the
two doors agree — and a client starts in its own home directory. Permissions a
client sends are applied, except setuid, setgid and sticky, which are masked off
rather than refused so that one bit cannot fail an entire `scp -p`. File size is
not a limit, because a write reaches the file 64 KB at a time at most rather than
reassembled in memory, and reads and writes take 64-bit offsets.

## A word on the SSH server

espix implements SSH itself rather than linking an existing one. The only SSH
server on the ESP component registry is GPL-or-commercial, which would have
forced the licence of any firmware image built on espix; mbed TLS was already
linked, and its PSA Crypto API covers most of what the protocol needs;
[Monocypher](https://monocypher.org) covers the rest, X25519 and Ed25519.

What that buys is one algorithm per role — `curve25519-sha256`, `aes256-ctr`,
`hmac-sha2-256-etm@openssh.com`, and an `ssh-ed25519` host key beside the
`ecdsa-sha2-nistp256` one — with the Terrapin (CVE-2023-48795) mitigation, and
little negotiation to get wrong.

What it costs is stated plainly: **this is a hand-rolled implementation of a
security protocol and it has not been audited.** That is a reasonable trade on a
trusted LAN and a bad one facing the internet — do not port-forward it. The host
private key is also stored in plaintext on LittleFS, consistent with espix's
trusted-code model: anyone who can read the filesystem can impersonate the
device.

## Crash handling and isolation

espix does **not** provide MMU-based memory isolation between apps on chips that
lack a real MMU (S3, and P4 to a lesser extent — see
[Targets](#targets)). This is a deliberate, accepted tradeoff,
conceptually similar to nommu Linux: apps run in a shared address space and are
expected to be trusted, self-compiled code, not a security sandbox for untrusted
binaries.

What espix does today:

- A hook on the panic path (`-Wl,--wrap=esp_panic_handler`, the same seam
  ESP-IDF's own test suite uses) intercepts every fault — `LoadProhibited`,
  `StoreProhibited`, illegal instruction, watchdogs, aborts.
- It records the core, exception class, faulting address, task name and espix
  pid into memory that survives the reset, prints one line, and then delegates to
  the normal handler. The next boot reports the post-mortem on the console and in
  `dmesg`:

  ```
  espix: fault: previous boot: fault in task 'main' at 0x4200f226 (StoreProhibited), core 0
  ```

  The `crash` command triggers this on demand. `coredump` inspects the full dump
  ESP-IDF writes alongside it. For a task that is stuck rather than crashed,
  `sudo kstack <pid>` lists the code addresses on its stack, innermost first,
  for `addr2line -e build-<target>/espix.elf` on the host: no serial needed.

On the S31, an app built with `tools/espix-cc` runs in U-mode, in an address
space of its own ([docs/USER-MODE.md](docs/USER-MODE.md)). Its fault is a
signal: it ends that app, and the board keeps running.

An M-mode app's fault, on either target, ends that app too, as an oops ends the
process on nommu Linux. When an app's task takes a load, store, fetch,
alignment, illegal-instruction or divide fault outside a critical section and
an interrupt, the exception resumes as task code in `espix_app_fault()`
(`components/espix_proc/app_fault.c`):
- the fault is reported, with whether it was in the app's code or the kernel's;
- the app's handler for the signal runs if it has one, and may `longjmp` out;
- otherwise the process ends with 128 + the signal, as `exit()` ends it. A
  thread's fault ends the whole process.

Xtensa reaches it through the exception table (`xt_set_exception_handler`),
RISC-V through a wrap of the vectors' panic entry. What it cannot save is
memory the app wrote before it faulted, a lock its task held inside the kernel,
a blown stack, and on Xtensa a `break` (what `__builtin_trap()` emits): those
still reboot.

A fault in the kernel's own tasks is not recovered, deliberately. A task may
hold the heap lock, a VFS mutex or a driver's, and rebooting is the honest
answer.

## Why not Linux on ESP32?
 - Only supports S31. espix should be able to support all ESP32 models.
 - Cannot do much with it yet.
 - espix kernel and apps can fully use both CPU cores.
 - Sticks to the ESP-IDF and its ecosystem.

## License

MIT — see [LICENSE](LICENSE).

Any code directly incorporated from other MIT-licensed projects
retains its original license notice; see individual file headers / a `NOTICE.md`
once added. Nothing is incorporated today: everything espix depends on is fetched
at build time rather than vendored into this tree.

**Five build-time patches, each written to be sent upstream** —
[tools/README.md](tools/README.md) has the detail, and
[docs/UPSTREAM.md](docs/UPSTREAM.md) the half that belongs to ESP-IDF rather than
to espix:

- `joltwallet/littlefs` gains a public custom-attribute API, because espix keeps a
  file's mode in a LittleFS user attribute and the port exposes no way to reach
  one, and a mount entry point, because espix registers the root VFS itself and
  needs the filesystem mounted without a name of its own.
- `fatfs`, which is built into IDF, gains the same kind of entry point — mount
  without registering a base path — for the same reason.
- `usb_host_msc` gains `READ CAPACITY(16)`, `READ(16)` and `WRITE(16)`, without
  which a disk past 2TiB is unreadable and its real size never reported.
- The `lwext4` core gains the metadata checksum seed, without which it refuses
  every ext4 volume e2fsprogs 1.47 or later makes.
- `vfs` holds `_lseek_r` at the 32-bit ABI the prebuilt C library reaches it
  with, so that `off_t` can be 64 bits.

Everything espix depends on is fetched by the IDF component manager at the
versions in `dependencies.lock.<target>` — `espressif/elf_loader`,
`espressif/esp_linenoise`, `joltwallet/littlefs`, `espressif/esp_tinyusb`,
`espressif/usb`, `espressif/usb_host_msc` and `espressif/esp_ext_part_tables`.
`esp_lwext4` and its lwext4 core are fetched at pinned commits into the gitignored
`external/` by `tools/patch-lwext4.py`, because the component manager's hash of a
git dependency with a submodule only matches on the machine that locked it.
The patches are applied to the downloaded copies on every configure, so a
reinstall or an upgrade restores them, and an anchor that has moved stops the build
by name rather than producing an image that is quietly missing something.

## Acknowledgements

- [annoyedmilk/esp32-s31-linux](https://github.com/annoyedmilk/esp32-s31-linux)
- [GrieferPig/esp32-s31-linux](https://github.com/GrieferPig/esp32-s31-linux)
- [paulneja/Linux-on-esp32-S3](https://github.com/paulneja/Linux-on-esp32-S3)
- Espressif ESP-IDF / FreeRTOS
- [Apache NuttX](https://nuttx.apache.org/) — prior art for nearly all of this,
  and the honest first stop for anyone who does not need to stay on ESP-IDF
