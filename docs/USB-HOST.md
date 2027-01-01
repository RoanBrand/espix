# The USB host port

espix drives what is plugged into its USB-OTG socket: storage, which `lsblk`
and `blkid` list and `mount` mounts; a keyboard and a mouse; and a hub in front
of them. Nothing is mounted until you, or `/etc/fstab`, ask.

```sh
$ lsblk
NAME   SIZE    TYPE FSTYPE LABEL
sda    29G     disk        SanDisk Ultra
└─sda1 29G     part vfat   MYSTICK
```

It is the same socket [USB-NETWORKING.md](USB-NETWORKING.md) uses for `usb0`,
and a build has one role or the other.

## Contents

- [The port](#the-port)
  - [One port, one role](#one-port-one-role)
  - [Configuration](#configuration)
  - [The stack](#the-stack)
  - [The S3 and the S31](#the-s3-and-the-s31)
- [Storage](#storage)
  - [lsblk and blkid](#lsblk-and-blkid)
  - [What it reports, and what it cannot](#what-it-reports-and-what-it-cannot)
  - [Hubs, and more than one device](#hubs-and-more-than-one-device)
- [Mounting](#mounting)
  - [How a volume is routed](#how-a-volume-is-routed)
  - [What mounting does, and does not do](#what-mounting-does-and-does-not-do)
  - [Devices in /dev](#devices-in-dev)
  - [/etc/fstab](#etcfstab)
- [Keyboard and mouse](#keyboard-and-mouse)
- [Checking it](#checking-it)
- [What it costs](#what-it-costs)

## The port

### One port, one role

The S3 and the S31 each have one OTG controller (`SOC_USB_OTG_PERIPH_NUM` is
1), so host and USB-NCM are a build-time choice: `ESPIX_USB_ROLE` under *espix
networking*. **Host is the default.** Two things follow from that:

- **There is no `usb0`.** A board reached over the cable at `192.168.7.1` is not
  reachable that way any more; `ESPIX_USB_ROLE_DEVICE` brings it back.
- **On an ESP32-S3-DevKitC-1, a hub in the OTG socket blocks the UART socket.**
  SSH over WiFi is then the only console. Check that SSH works before plugging
  the hub in. If you can't reach the board, unplug the hub; it does not need a
  reflash.

The P4 has two OTG controllers, so it could be a host on one and USB-NCM on the
other. espix still builds one role there, because no board file says which
socket reaches which controller.

### Configuration

| config | what it does |
|---|---|
| `ESPIX_USB_ROLE_HOST` | the OTG port is a host. **Default** |
| `ESPIX_USB_ROLE_DEVICE` | USB-NCM and `usb0`. `lsblk`, `blkid` and `mount` stay, and say `usb host was not built into this image (CONFIG_ESPIX_USB_ROLE_HOST)` |
| `ESPIX_USB_NCM_ENABLED` | depends on the device role |
| `USB_HOST_HUBS_SUPPORTED` | `y` in `sdkconfig.defaults`. Upstream defaults to `n`, and then the devices behind a hub never enumerate, with nothing logged |
| `LOG_MAXIMUM_LEVEL_DEBUG` | set in `sdkconfig.defaults`, because the USB stack logs almost everything at DEBUG and without it those lines are not in the image. The runtime level stays INFO: it costs image size, not noise |
| `ESPIX_USB_VERBOSE` | raises the USB tags (`USBH`, `ENUM`, `EXT_HUB`, `EXT_PORT`, `HUB`, `HCD DWC`, `USB HOST`, `USB_MSC`) to DEBUG at boot. The switch to reach for when a device does not appear: with it off, a failed enumeration and an empty socket look the same. It fills the kernel ring |
| `ESPIX_USB_VERIFY_READS` | reads each of the first N block reads after boot twice, and re-reads until two agree. Off (0) by default; for a device that returns wrong data and reports success ([KNOWN-ISSUES.md](KNOWN-ISSUES.md#storage)) |
| `ESPIX_FS_EXFAT` | exFAT in FatFs: `n` in Kconfig, `y` in `sdkconfig.defaults` |

`log <tag> <level>` does at runtime what `ESPIX_USB_VERBOSE` does at boot, for
any IDF tag: `log USB_MSC debug`, or `log "*" debug`. It is IDF's
`esp_log_level_set()`, and root only to set. `dmesg -n` is different: it decides
which of espix's own log lines reach the console. The two number their levels
differently (espix `err`..`debug` is 0-3, IDF `none`..`verbose` is 0-5), so use
the words. `verbose` is compiled out.

An existing `sdkconfig` beats `sdkconfig.defaults`, silently
([ARCHITECTURE.md](ARCHITECTURE.md#build-and-configuration)). Check that
`CONFIG_USB_HOST_HUBS_SUPPORTED` is in the generated `sdkconfig`, not only in
the defaults.

### The stack

IDF 6.x ships no USB host component; it moved out of the tree at 6.0. The
host stack comes from managed components in `main/idf_component.yml`:

| component | what it is |
|---|---|
| `espressif/usb` | the host library: enumeration, transfers, the hub driver |
| `espressif/usb_host_msc` | mass storage: bulk-only transport and SCSI. Patched by `tools/patch-msc.py` for `READ CAPACITY(16)` and `READ(16)`/`WRITE(16)` |
| `espressif/usb_host_hid` | keyboard and mouse |
| `espressif/esp_ext_part_tables` | the partition type table. The MBR walk itself is espix's ([below](#what-it-reports-and-what-it-cannot)) |

**Both stacks are always fetched, and only one is linked.** The component
manager resolves manifests before Kconfig exists, so it cannot see
`CONFIG_ESPIX_USB_ROLE`. The `REQUIRES` stay unconditional too, because IDF
reads each `CMakeLists.txt` once before `CONFIG_*` exists. What the role decides
is what is built: `espix_usb` adds `host.c` only in a host build, and `espix_net`
adds `usb_ncm.c` only in a device build.

**Four tasks**, in `components/espix_usb/host.c`:

| task | priority | stack | job |
|---|---|---|---|
| `usb:lib` | 5 | 4096, PSRAM | calls `usb_host_lib_handle_events()` forever; without it nothing enumerates |
| `USB MSC` | 5 | 4096 | the class driver's own task, where its transfer completions arrive |
| `usb:mon` | 4 | 3072, internal | the monitor client: device names for `lsusb`, and removals |
| `usb:dev` | 3 | 6144, PSRAM | installs, reads the partition table, applies `/etc/fstab` |

**The MSC callback only queues and returns.** A client's transfer completions
are delivered only from inside `usb_host_client_handle_events()`, which is
where the driver calls back from. An install started inside that callback
waits for completions that only the blocked loop could deliver: each transfer
then burns its full 5 s timeout, and the ready-state retry does that up to fifty
times. Espressif's own example does this. `usb:dev` does the work instead: a
device is listed about 1 s after it arrives.

`usb:dev` also sweeps the device pool every 5 s when nothing is queued, and
claims anything storage-shaped without a driver. That covers an attach event
that never arrives. A device that fails to attach is left alone for a minute,
so one refused device does not fill the log. The same machinery by hand:

| command | what it does |
|---|---|
| `lsusb [-v]` | what the port sees, hubs included, and the pool and client counts |
| `usbscan` | claim every storage device the pool is offering, now |
| `usbprobe <addr>` | claim one, and print the step that refused |

### The S3 and the S31

| | S3 | S31 |
|---|---|---|
| PHY | full speed | high speed only (`SOC_USB_FSLS_PHY_NUM` is 0); full- and low-speed devices still work through it |
| host channels | 8 | 16 (TRM v0.2) |
| DMA buffers | internal RAM: the USB-DWC DMA cannot reach PSRAM, so reads use `MALLOC_CAP_DMA` | can be PSRAM (`USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM`, available from `espressif/usb` 1.6); espix leaves it off, untried |

The measurements in this document are the S3's.

## Storage

### lsblk and blkid

`lsblk` is the command to run after plugging something in:

| column | what it is |
|---|---|
| `NAME` | `sda`, `sdb`… in slot order, `sda1`… for the partitions. The number is the table entry's, so a skipped entry leaves a gap, as in `fdisk` |
| `SIZE` | the device's size, formatted as `ls -lh` does (`29G` where Linux's `lsblk` says `28.7G`) |
| `TYPE` | `disk` or `part` |
| `FSTYPE` | the partition's filesystem, or on a disk row the filesystem the disk itself carries (a superfloppy); `unreadable` when sector 0 could not be read |
| `LABEL` | the volume label, or for a disk with no filesystem of its own, its product string |

Columns are sized per listing:

```
NAME   SIZE    TYPE FSTYPE                   LABEL
sdb    466G    disk                          Elements 25A3
├─sdb1 200G    part exfat/ntfs (unsupported) MYBOOK
└─sdb2 266G    part linux (unsupported)
```

`blkid` gives the same facts as `KEY="value"` lines, for scripts:

```
$ blkid
sda: TYPE="disk" PRODUCT="SanDisk Ultra" SERIAL="4C530001120509116250" VID="0781" PID="5583" SIZE="30752030720"
sda1: TYPE="vfat" LABEL="MYSTICK" START="1048576" SIZE="30719950848"
```

Unlike Linux's `blkid`, a disk line's `TYPE` is `disk`, and keys with no value
are left out. A disk line also carries `PTUUID` for an MBR disk, and
`SKIPPED="1"` when the table held entries espix could not show.

`lsblk` takes a disk as an operand and `blkid` a disk or a partition. An operand
that names nothing is refused. Neither prints anything when nothing is attached.

### What it reports, and what it cannot

- **MBR and GPT.** Sector 0 is parsed. If LBA 1 carries `"EFI PART"`, the GPT
  array is walked instead. The signature is the test, not the protective MBR's
  `0xEE`, because a hybrid installer image carries both tables and the GPT is
  the real one. A GPT entry's type GUID names the row (`msdata`, `msreserved`,
  `linux`, or `vfat` for an EFI System Partition), and the partition's own boot
  sector has the last word. `PARTUUID` is the entry's GUID, spelled as Linux
  spells it. The header CRC32 and the entry-array checksum are checked, and each
  GPT sector is read until two consecutive reads agree, because a drive that
  returns wrong bytes once in a while once lost its whole table that way.
- **The MBR walk is espix's, not the library's.** The library treats a `0x00`
  type byte as an empty entry, but a hybrid ISO (Arch and CachyOS installers)
  types its first, real entry `0x00`. Before library 1.0.0 that also ended the
  table, and the FAT EFI partition after it, the only thing on such a stick
  espix can mount, went with it. For espix an entry is empty when it has no
  start and no size. The type table is still the library's
  ([UPSTREAM.md](UPSTREAM.md) carries the report).
- **A disk with no table is a superfloppy**: one volume over the whole device.
  Sector 0 is then the filesystem's own boot sector. FAT gives `vfat`, its label
  and its serial. exFAT gives its serial and its label, which is read from the
  root directory. NTFS is named, with no label (that lives in `$Volume`). ext
  (superblock at 1024: label, UUID, and ext2, ext3 or ext4 from its feature
  words) and ISO 9660 (descriptor at 32768) are found by reading further in. A
  disk nothing recognises stays bare, as Linux's `blkid` leaves it.
- **Unsupported filesystems are named, not hidden**: `exfat/ntfs` (one MBR code
  covers both), `linux` (`0x83`), `ext4`/`ext3`/`ext2`, `iso9660`, `bitlocker`,
  and `gpt` for a protective MBR whose GPT could not be read, each marked
  `(unsupported)` when this build has no driver for it. `0xEF` (EFI) is `vfat`
  and mountable.
- **BitLocker is checked before FAT.** BitLocker To Go writes a lookalike FAT32
  boot sector on purpose, and only a fixed GUID past the boot code, at one of
  two offsets, gives it away (libbde's layout). A BitLocker partition on a
  Samsung T9 read as `vfat` until this check existed.
- **Labels come from the filesystem's first sector**: the 11 bytes at `0x2B`
  (FAT12/16) or `0x47` (FAT32), chosen by the type string the formatter wrote.
  `NO NAME` reports no label. Bytes are copied as they stand, not transcoded.
  An ISO's 32-byte volume identifier is read from its descriptor.
- **Four partition rows per disk.** A GPT array holds 128 entries, and a disk
  with more than four partitions says so: `sda: entries not shown (an
  unnameable type, or an entry outside the device)` under the table, and
  `SKIPPED="1"`. The same note covers an entry with an unknown type or one
  pointing outside the device. Logical partitions inside an extended partition
  (`0x05`/`0x0F`) are not read.
- **Disks past 2 TiB.** When `READ CAPACITY(10)` saturates at `0xFFFFFFFF`
  blocks, `READ CAPACITY(16)` is tried, and reads and writes use the 16-byte
  commands (`tools/patch-msc.py`). A device that answers `(10)` cleanly costs
  nothing extra. The size comes from the block device's 64-bit
  `geometry.disk_size`, so a partition past 2 TiB passes the bounds checks.
- **Four device slots**, `sda` to `sdd`. A fifth device is refused with a log
  line. A name stays with its device while it is plugged in.

### Hubs, and more than one device

A hub works once `USB_HOST_HUBS_SUPPORTED` is set
([Configuration](#configuration)); hubs behind hubs are on by default.

**On the S31, no slower device behind a USB 2.0 hub.** Most keyboards and mice are slower, and the log says
`transaction translator (TT) is not supported`: IDF's host library (`hub.c`) does not have that part of USB 2.0. Plug
such a device into the board itself, or into a USB 1.1 hub. The S3 runs every hub at the slower speed, so it has no such limit.

**On the S3, one storage device at a time.** Its USB core has eight host
channels, read from `GHWCFG2` at install, and every pipe takes one:

| consumer | channels |
|---|---|
| the root port's control pipe | 1 |
| a hub: control pipe and interrupt endpoint | 2 |
| a storage device: control, bulk IN, bulk OUT | 3 |
| a second storage device | 3 more, which do not fit |

The second device enumerates (`lsusb` lists it) and is then refused:

```
E HCD DWC: No more HCD channels available
W usb: device at address 4: no free host channels (hcd_pipe_alloc); a second storage device does not fit
```

The first device to enumerate wins, and when it is pulled the second attaches on
the next sweep. So a hub takes one storage device plus things that are not
storage, such as a keyboard. The S31 has 16 channels, which on paper fits two
storage devices behind a hub; that has not been tried, and only two FAT volumes
can be mounted at once anyway ([below](#what-mounting-does-and-does-not-do)).

Hotplug works both ways, including a stick pulled mid-read. The name is
released, and the next device takes the next free slot:

```
D USB_MSC: Device suddenly disconnected
I usb: sda: removed
I usb: addr 4 looks like storage; claiming it
I usb: sda: addr 4 PSSD T9 (04e8:61fd) 2199023255040 bytes, 1 partition
```

## Mounting

`mount sda1 /mnt` (or `mount /dev/sda1 /mnt`) mounts FAT, exFAT or ext2/3/4;
`ls` and `cat` then reach it like any directory, and `umount /mnt` gives it
back. A program has Linux's `mount()` and `umount2()` for the same, so BusyBox's
`mount` and `umount` work too. The command, `/etc/fstab` and the system calls all go
through `components/espix_mount`, which has the rules below.

### How a volume is routed

espix routes mounts itself. It does not register them with IDF's VFS, because
espix's VFS sits at IDF's fallback prefix `""`: anything IDF registers at `/mnt`
would be matched before espix sees the path, skipping `resolve()`, the
permission check and `confine`. Instead `components/espix_fs/vfs.c` keeps a
mount table (`s_mounts[ESPIX_FS_MAX_MOUNTS]`: the root plus three), picks the
longest matching prefix, and calls the filesystem's ops directly, so
`/mnt/photo.jpg` takes the same path and check as `/etc/passwd`.

| piece | what it is |
|---|---|
| `espix_vfs_add_mount()` / `_del_mount()` | publish and remove a filesystem at a prefix; the root is slot 0 |
| `espix_fs_meta_t` | where a mount's modes and owners come from: `LOWER` for a filesystem that keeps them (ext's inodes; FAT's are the mount owner), `ESPIX` for littlefs (a user attribute), `NONE` for a path no mount claims |
| `components/espix_fs/fat.c` | IDF's FAT ops behind shims that strip the mount prefix |
| `components/espix_fs/ext.c` | ext2/3/4 over lwext4 |
| `tools/patch-fatfs.py` | patches IDF's FatFs: a mount without registering, exFAT, 64-bit LBAs |

A lower filesystem's fd passes through unchanged. IDF allocates those from one
global table, so they cannot collide. An array indexed by fd says which mount an
fd belongs to, and the same idea, keyed by pointer, covers `DIR` handles.

**IDF's FatFs is patched, because mounting through IDF means registering.**
Every public mount entry point ends in `esp_vfs_register_fs()`, the ops tables
are file-scope static, and the context the ops need is built inside
`esp_vfs_fat_register()`. `tools/patch-fatfs.py` adds `esp_vfs_fat_ctx_create()`,
`esp_vfs_fat_ctx_free()` and `esp_vfs_fat_get_ops()`, lifting the context
construction out rather than copying it. `tools/esp_vfs_fat-ctx.patch` is the
same change ready to send upstream. fatfs is a built-in IDF component with no
registry override, so this patches the IDF tree. The script checks the IDF
version and every anchor, and CMake reconfigures when a patched file changes.

**exFAT needs more than `FF_FS_EXFAT`.** That flag and `FF_LBA64` are both
hardcoded `0` in IDF's `ffconf.h`, and without `FF_LBA64` FatFs refuses any
volume past 2 TiB. Under both, `ff_diskio_impl_t`'s read and write took
`uint32_t` sectors, silently truncating a 64-bit LBA. The patch gives them the
`DISKIO_SECT` type, so a mismatch is a build error. `diskio_sdmmc.c`,
`diskio_wl.c` and `diskio_rawflash.c` keep their 32-bit APIs. exFAT is covered
by Microsoft patents; the licence question is open in
[ROADMAP.md](ROADMAP.md#filesystem).

### What mounting does, and does not do

- **Nothing on a USB device is ever formatted.** IDF's mount helpers will
  `f_mkfs()` a volume that does not look like FAT; espix never asks. A failure
  names its `FRESULT`: "not a FAT filesystem" and "drive not ready" are
  different news.
- **A filesystem without a driver is refused**, and `lsblk` names it. NTFS is
  recognised and never mounted. `/proc/filesystems` lists what can be.
- **ext2/3/4 mounts read-only unless `-o rw`** (fstab: `rw`), but for `mount()`,
  where not saying `MS_RDONLY` asks for it. Writable needs a
  journal, and writes go through lwext4's experimental extent code
  ([KNOWN-ISSUES.md](KNOWN-ISSUES.md#filesystem)). A journal that a crash or a
  pull left behind is replayed at the next mount, read-only too, as Linux does.
- **FAT has no modes.** Everything is `0777` less the umask of who mounted it,
  so `0755`, as on Linux. `-o umask=`, or `fmask=` and `dmask=` for files and
  directories, says otherwise: `umask=0` lets everyone write. `chmod` is refused.
- **A volume belongs to whoever mounted it.** FAT stores no owner, so the mount
  carries the mounting session's `uid` and `gid`, as Linux's `uid=`/`gid=` does.
  `-o uid=,gid=`, which are root's to give, set them. `sudo mount` gives a
  root-owned volume.
- **Root, or the mount point's owner**, may mount; whoever mounted it, or root,
  may unmount. `mount` with no arguments lists mounts, for anyone.
- **A user's mount is `nosuid`**, whatever they ask for: a program's set-id bits do
  not count on it. So is one `/etc/fstab` gives a user. `-o nosuid` and `noexec`
  are there for the others.
- **`-o remount,…`** changes `ro`, `nosuid` and `noexec`. For a volume it is an
  unmount and a mount, so it is refused while anything is open there. `/` has `ro`
  and `rw` only.
- **No bind mounts, no moving one, no tmpfs or proc elsewhere**, and one mount to a
  directory and to a device: `EINVAL`, `ENODEV` and `EBUSY`.
- **`-o ro` refuses writes before the disk is touched.** The flag goes on the
  block-device view espix owns, not on the shared disk handle, so it does not
  outlive the mount. FatFs then answers `FR_WRITE_PROTECTED`. `mount` prints
  `(ro)`.
- **`umount` refuses while a file is open** on the mount, and says `busy`.
- **Unplugging a mounted stick is handled, mid-write too.** An idle pull
  unmounts. With a file open, the mount is marked dead: every operation answers
  `EIO`, `df` skips it, and `umount` succeeds once the file is closed. The block
  device fails every read and write from the pull on, and is freed when the last
  mount lets go. An ext volume's journal is replayed at its next mount.
- **`df` lists every mounted filesystem.**
- **Two FAT volumes at a time.** `CONFIG_FATFS_VOLUME_COUNT` is IDF's default,
  2. Raising it is not free: with `CONFIG_FATFS_SECTOR_4096` FatFs keeps a 4 KB
  sector window inside each `FATFS`, so each volume costs 4 KB of `.bss` from
  boot, mounted or not. `ESPIX_FS_MAX_MOUNTS` rises with it.
- **`/mnt` is in the boot skeleton.**

### Devices in /dev

`/dev/sda` and `/dev/sda1` exist while the device is attached: `ls /dev` lists
them, `stat` reports the medium's size, and `mount`, `umount` and `blkid` take
`sda1` and `/dev/sda1` alike. Opening one answers `EOPNOTSUPP`: raw block I/O
would need its own rules, such as refusing a mounted device.

espix_fs knows nothing of USB and espix_usb nothing of the VFS.
`espix_usb_set_dev_hook()` fires on attach and detach, and
`components/espix_mount` turns that into `espix_dev_register_block()` /
`espix_dev_unregister_block()`, and applies `/etc/fstab`.
The node pool is fixed at twenty (four disks, four partitions each).

### /etc/fstab

Mounting on attach is policy in `/etc/fstab`, espix's own format. The file is
created with every example commented out the first time an attach looks for it,
so nothing mounts by default:

    <device>       <mount point>   [owner]   [options]

    device       what lsblk prints: sda1, or sd*1 for partition 1 of any disk
    mount point  a template; %s becomes the device name
    owner        an account name, a uid, or - for root; esp if left out
    options      comma-separated: noauto, ro, rw, nosuid, noexec, uid=, gid=, umask=

- **Options** parse as Linux's do. An unknown one is skipped, and logged. `uid=` and
  `gid=` win over the owner column. With no owner, the volume is esp's, not
  root's: an attach has no session to inherit from.
- **The device** is a name, a `*` wildcard, or an identity. A name is a slot
  letter and moves with the plugging order, so prefer an identity, which
  `blkid` prints:

      LABEL=BIGFAT            the volume label
      UUID=3E4A-1C7B          the FAT volume serial
      PARTUUID=5f8b1c2a-01    the MBR disk signature and entry number
      PARTUUID=707cf9a1-11d6-4095-94c7-2880e6f359db
                              a GPT partition's own GUID

  Matching ignores case. An identity must match exactly one volume: two that
  share one mount neither, and the log says so. A volume with no label, or a
  zero signature or GUID, has no identity to match.
- **The mount point.** One built from a template is created, parents included.
  A literal one must exist, as on Linux. Pair an identity with a literal path
  for a mount that never moves: `UUID=3E4A-1C7B   /media/backup   esp`.
- **`noauto`** leaves an entry until someone mounts it by hand.
- **The owner** may unmount it.
- The volume is unmounted when its device goes.

A wildcard on a four-partition stick would want more volumes than FatFs has,
which is one reason nothing is on by default.

## Keyboard and mouse

`components/espix_usb/hid.c` decodes boot-protocol keyboard and mouse reports
for the console, the desktop and apps. Only boot interfaces
(`bInterfaceSubClass` 1) are taken; others are logged with that reason. A
keyboard report is the set of keys held now, so a keystroke is the difference
between two reports.

**`SET_PROTOCOL(BOOT)` is sent before the interface starts, and it stays.** A
Logitech receiver never answers it: the keyboard interface's request sits out
the 5 s timeout, and the mouse interface's cannot be submitted meanwhile.
Without the request, though, the mouse interface stays silent. Sending it before
`start()` pays the 5 s once, at attach. tinyusb tracks the same receiver
behaviour as
[hathach/tinyusb#2436](https://github.com/hathach/tinyusb/issues/2436).

**The receiver sometimes fails to enumerate when powered up with the board**:
`CHECK_SHORT_DEV_DESC FAILED`, the root port is disabled, and nothing retries
until it is replugged. It is intermittent and has not been seen lately. If it
returns, try a retry after the port is disabled, and a longer delay between VBUS
and the first control transfer.

## Checking it

1. **SSH first**, over WiFi, before a hub goes in.
2. **Nothing attached:** `lsblk` prints nothing and exits 0, and `dmesg` shows
   `usb: host mode, 4 device slots`.
3. **A stick in:** `dmesg` shows it within a second, and `lsblk` lists it.
4. **Mount it:** `mount sda1 /mnt` is silent; `mount` lists
   `sda1 on /mnt type vfat`; `ls` and `cat` read it; `umount /mnt` empties the
   list. Worth seeing once each: an exFAT/NTFS or ISO partition refused by name
   (exFAT only when `ESPIX_FS_EXFAT` is off), and `umount` answering `busy`
   with a file open.
5. **Pull it out**, unmounted: `dmesg` says `sda: removed`, and the name is
   free for the next device. `free` before and after shows the slot's memory
   returned.
6. **A hub:** non-storage devices list in `lsusb`, one storage device attaches,
   and on the S3 a second is refused for want of channels.
7. **`make test SUITE=usb`** runs `75-usb.sh`: the role, no `usb0`, `lsblk`,
   `blkid`, a read-only mount, and the enumeration checks, which skip when
   nothing is plugged in. `SUITE=net` asserts a host build has no `usb0`.

## What it costs

S3, ESP-IDF 6.1, shipped defaults:

| build | `espix.bin` |
|---|---|
| `ESPIX_USB_ROLE_HOST` | 1,306,128 B |
| ... with mounting (FatFs) | 1,336,080 B |
| `ESPIX_USB_ROLE_DEVICE` | 1,260,016 B |

The host stack costs about 46 KB of image over TinyUSB NCM, including the DEBUG
format strings `LOG_MAXIMUM_LEVEL_DEBUG` compiles in for the whole system.
Mounting adds about 29 KB, and exFAT about 7 KB, with no static RAM. These
figures predate ext2/3/4 and HID. `nm` confirms one stack per build: the host
build has `usb_host_install`, `msc_host_install` and `esp_mbr_parse`, and no
`tinyusb_driver_install`.

Stack high-water marks: `usb:lib` 3352 B of 4096, `USB MSC` about 2100 of 4096,
and `usb:dev` 4540 of 6144 while applying an fstab mount. Measure internal-heap
headroom with `free` on the build you care about, with a device attached and
detached.
