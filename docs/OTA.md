# espix OTA: kernels as files, installed by a loader

espix updates its kernel over the network. A kernel version is a file in
`/boot`; a small loader in its own slot installs one into the kernel slot; and
IDF's rollback state brings the previous kernel back when a new one does not
come up. The running kernel never writes a slot, and the loader never touches
the network.

Only the kernel is updated. The rootfs, `/bin` and `/etc` are not (see
[Limits](#limits)). Open issues are in
[KNOWN-ISSUES](KNOWN-ISSUES.md#updates-and-crash-dumps).

## Contents

- [Using it](#using-it)
  - [The `upgrade` command](#the-upgrade-command)
  - [From a laptop](#from-a-laptop)
  - [The update check and the greeting](#the-update-check-and-the-greeting)
  - [Configuration](#configuration)
- [How it works](#how-it-works)
  - [The layout](#the-layout)
  - [Who does what](#who-does-what)
  - [Rollback](#rollback)
  - [Integrity](#integrity)
  - [Space in `/boot`](#space-in-boot)
  - [One image for every flash size](#one-image-for-every-flash-size)
  - [The loader](#the-loader)
  - [Versions, and what counts as an update](#versions-and-what-counts-as-an-update)
- [Releases](#releases)
  - [Publishing](#publishing)
  - [The manifest](#the-manifest)
  - [GitHub as the repository](#github-as-the-repository)
- [Decisions and limits](#decisions-and-limits)
  - [Decisions](#decisions)
  - [Limits](#limits)
  - [Open](#open)
- [Sources](#sources)

## Using it

### The `upgrade` command

Installing is root only. Every form that installs ends by queueing a file and
selecting the loader; the image goes in at the next `reboot`.

| Command | Does |
|---|---|
| `upgrade` | Check the manifest, prompt y/N, download into `/boot`, queue it |
| `upgrade -y` / `--yes` | The same without asking |
| `upgrade --check` | Report only. Exits 0 when current, 100 when an update exists (as `dnf check-update`), 1 on error |
| `upgrade <url>` | Download that image into `/boot` and queue it |
| `upgrade --file <path>` | Queue an image already on the rootfs, without copying it into `/boot` |
| `upgrade --rollback` | Queue the previous kernel kept in `/boot` |
| `upgrade --slots` | Each slot's role, otadata state, offset and size, and the images in `/boot` with their good / previous / pending roles |

`--file` refuses a path outside the rootfs (a mounted disk, say), because the
loader mounts only the rootfs; copy the image to `/tmp` first. It checks the
image magic so a truncated upload is refused at once rather than at the loader.

`upgrade` runs on an internal-RAM stack (`.internal_stack = true`), the one
command that must. Queueing ends in `esp_ota_set_boot_partition()`, which mmaps
the loader slot's first page to validate it. The MMU is rewritten with the
external-memory cache frozen, and on the S31 flash and PSRAM are both behind
that cache, so a PSRAM stack panics there (`esp_mm`'s
`s_task_stack_is_sane_when_cache_frozen`).

### From a laptop

`make flash-ota` finds the board in the gitignored `.espix/hosts`, prunes
`/boot` down to the running kernel, and then does:

    scp build-esp32s31/espix.bin esp@<board>:/tmp/espix.bin
    ssh esp@<board> 'sudo upgrade --file /tmp/espix.bin'
    ssh esp@<board> 'sudo reboot'

`/tmp` is cleared at boot, so the reboot that installs the image also reclaims
it; nothing has to delete it, and nothing can race the loader. If the file is
gone when the loader runs, the loader says so and boots what is installed.

Other targets:

- `make flash-monitor` flashes over serial without a reset of its own, so the
  monitor's reset is the only one and the loader's lines are visible.
- `make flash-all` is the cable recovery: bootloader, table, loader, kernel and a
  fresh rootfs.

Streaming an image in on stdin (`cat espix.bin | ssh ... upgrade --stdin`) is
not supported; push the file with `scp`.

### The update check and the greeting

`autoupdate.timer` runs `upgrade --check` every six hours.

`upgrade --check` records its verdict in `/var/lib/espix/update`, a plain text
file, so `cat` shows why the greeting says what it says. Only root can write
it: the check as a user reports without recording.

The greeting reads that file and never the network. With an update cached it
shows a row:

    Updates   espix 0.4.2; run 'upgrade'

and nothing when there is none.

`CONFIG_ESPIX_OTA_AUTO_CHECK` builds the older resident checker instead: a
low-priority task woken by an `IP_EVENT`, due at most once per
`CONFIG_ESPIX_OTA_CHECK_PERIOD_S` on the monotonic clock, with a 15-minute
backstop timer. It is deprecated and off, since the unit does the same work and
exists only while it runs. `/etc/espix.conf` `ota.auto_check=off` disables it
when built.

### Configuration

| Option | Default | Effect |
|---|---|---|
| `CONFIG_ESPIX_OTA_ENABLED` | y on 8 and 16 MB flash | Compiles `upgrade` and the check. It gates code, not layout: the tables carry both slots either way |
| `CONFIG_ESPIX_OTA_BASE_URL` | `https://github.com/RoanBrand/espix/releases/latest/download` | The device fetches `<base>/espix-ota.json` |
| `CONFIG_ESPIX_OTA_TIMEOUT_MS` | 30000 | Network timeout |
| `CONFIG_ESPIX_OTA_ALLOW_HTTP` | n | Plain-HTTP sources, for pulling from a laptop. The one switch that makes the transport unauthenticated |
| `CONFIG_ESPIX_OTA_AUTO_CHECK` | n | The deprecated resident checker |

At run time, `/etc/espix.conf` `ota.url=` overrides the whole manifest URL, to
pin a version or point at a development server. It is re-read on every use.

## How it works

### The layout

Every table, on both chips, is the same through the kernel slot:

```
# Name,     Type, SubType,  Offset,    Size
nvs,        data, nvs,      0x9000,    0x4000
otadata,    data, ota,      0xd000,    0x2000
phy_init,   data, phy,      0xf000,    0x1000
coredump,   data, coredump, 0x10000,   0x10000
ota_0,      app,  ota_0,    0x20000,   0x40000      # loader, 256 KiB
ota_1,      app,  ota_1,    0x60000,   0x480000     # kernel, 4.5 MiB
storage,    data, littlefs, 0x4E0000,  rest of flash
```

`storage` is 3.125 MiB on 8 MB flash, 11.125 MiB on 16 MB and 27.125 MiB on
32 MB (`partitions/<target>-<size>.csv`). `nvs` at 0x4000, as in IDF's two-OTA
example, lets the first app start at 0x20000 behind a 64 KiB coredump, with no
gaps and every app slot on a 64 KiB boundary.

Today's images: the S3 kernel is about 2.6 MB and the S31's about 3.9 MB of the
4.5 MiB slot; the loader is 207 KB (S3) and 224 KB (S31) of 256 KiB. The loader's
margin is deliberate: it is the recovery path.

- **The loader is `ota_0`, not `factory`.** `factory` is not an OTA subtype, so
  `esp_ota_set_boot_partition()` cannot select it and `esp_ota_begin()` on it is
  `ESP_ERR_INVALID_ARG`. As `ota_0` it is writable and selectable like any slot.
- **The loader comes first.** A blank otadata boots `ota_0`, so the loader runs
  before any kernel on a fresh flash and after every update. That is what lets
  it write the partition table before a kernel exists. The cost is one extra
  reset on a fresh flash.
- **`otadata` holds the choice and the rollback state**: two alternately written
  copies of `{ota_seq, ota_state, crc}`, so a power cut mid-write cannot corrupt
  it. All-0xFF boots `ota_0`.
- **The layout is fixed once it is in the field.** IDF's OTA writes inside
  partitions and never moves one. Growing the kernel slot moves `storage`, and
  littlefs neither moves nor resizes, so `/` would have to be copied off (a USB
  disk does it: `cp -a / /mnt/sda1/`), reformatted and restored. Until a
  migration is needed, the answer is a cable and `make flash-all`.

IDF prints one harmless build warning: it checks the kernel against the first
app partition, the loader, and reports `ota_0` too small. The kernel goes to
`ota_1` and fits.

### Who does what

The kernel archives itself and queues; the loader only installs a file that is
already there.

- **Kernel, on boot:** if `/boot` has no file for its own build id, copy its own
  partition to `/boot/espix-<version>-<build>.bin`. A freshly flashed board so
  gains a rollback target. Reading its own slot is safe; nothing writes `ota_1`
  while the kernel runs.
- **Kernel, on `upgrade`:** put the image in `/boot` (or name a file already on
  the rootfs), set NVS `pending` to it, select `ota_0`. A name means a file in
  `/boot`; an absolute path means install it from where it is and keep no copy.
- **Loader, every run:** if `ota_1` is `ABORTED`, install `good`; else if
  `pending` is set, install that; else nothing. Then select `ota_1` and reboot.
  It verifies the file before erasing `ota_1`, so a bad file leaves the
  installed kernel alone and `pending` is cleared. If a verified file still
  fails to install, the slot is already erased, and the loader puts `good` back.
  With no `good` to restore, it stops and says so rather than loop.
- **Kernel, on confirm:** `previous = good`, `good = <itself>`, `pending`
  cleared, and every other image in `/boot` deleted.

The names live in NVS namespace `espix_boot` (`good`, `previous`, `pending`),
not on the rootfs being replaced, so they survive a rootfs wipe. Whether the
last kernel confirmed is otadata's to say, and IDF maintains it.

The invariant: every image in `ota_1` has a file in `/boot`, and the loader only
writes `ota_1` from one of those files. A wiped rootfs breaks it; the kernel
repairs it by archiving itself at the next boot.

```
/boot/espix-0.4.1-26ea8a3ab.bin   good
/boot/espix-0.4.2-9f1c2b7d4.bin   pending
```

### Rollback

`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` is on in both the kernel and the loader.

- The loader's `esp_ota_set_boot_partition()` marks the kernel `NEW`; the next
  boot makes it `PENDING_VERIFY`. A kernel that does not confirm before the
  following reset becomes `ABORTED`, so the bootloader boots the loader, which
  restores `good`. One attempt, no retry counter; a panic in early init rolls
  back for free.
- **The loader must have rollback enabled.** IDF writes `NEW` only when the app
  doing the writing has it. Without it the kernel is left `UNDEFINED`, never
  becomes `PENDING_VERIFY`, and is never rolled back.
- **The kernel confirms at the end of `espix_main.c`**
  (`espix_ota_confirm_boot()`), once every component has started and the network
  has come up or failed, or after 15 seconds. It does not wait for a login, which
  would break a headless boot. It then archives itself if `/boot` has no copy;
  `upgrade` waits for both.
- **The bootloader is not updated**, so a kernel cannot count on what a newer one
  does. The S31's puts the flash in the mode it runs from itself
  (`tools/s31-flash-mode.patch`); on a chip that will not take it, it restarts
  before touching a file, and is rolled back.
- **A manual rollback** is `upgrade --rollback`: it queues `previous`.
  Confirming it swaps the pair again. The automatic path never uses `previous`;
  a failed boot always restores `good`.

This is the division of labour of Ubuntu's piboot A/B on the Pi: the system
decides late in boot that it is healthy, and a fallback is one boot away.

### Integrity

Two hashes live in an image:

- `app_elf_sha256` in the descriptor, a SHA-256 of the ELF patched in by
  esptool. Its first nine hex digits are the build id `uname -v` prints and the
  `/boot` filename carries.
- An appended SHA-256 of the image itself, which `esp_image_verify()` checks.

Each step checks against something independent of the bytes it is checking:

- **Archiving the running image** first runs `esp_image_verify()` on the slot,
  so a corrupt flash is refused rather than certified by its own digest.
- **The archive copy** is then checked by `espix_ota_verify_file()` against the
  same appended hash, and redone up to three times. One S3 archive in five once
  came out with a single flipped bit (0xA8 for 0xE8); unchecked, the loader wrote
  it, `esp_ota_end()` refused it with the kernel slot already erased, and the
  board needed a serial reflash. The cause of the flip is not known.
- **Queueing any file** (a download, `--file`, `--rollback`) runs the same
  check, so a changed file is refused at `upgrade` rather than at the loader.
- **A download** is hashed against the manifest's `sha256` before it is
  recorded as pending, so a bad download is reported to the session that
  fetched it.
- **The loader** verifies again before erasing `ota_1`.

### Space in `/boot`

Images live on the rootfs, so space is checked rather than assumed. Steady state
is two files, `good` and `previous`.

- A download refuses when it would leave less than 64 KiB free on `/`
  (`no room: N bytes free on /`). Nothing is deleted to make room.
- Confirming deletes everything but `good` and `previous`; the archive after it
  copies only if 5% of `/` stays free. Otherwise it warns and skips.
- `tools/flash-ota.sh` deletes every kernel but the running one before it pushes.

This is where the loader design is weaker than A/B: two fixed slots always have
room for an image, and a full rootfs does not. On an 8 MB module the rootfs is
3.125 MiB, so the S3 has room for one archived kernel, and the S31's 3.9 MB
kernel fits neither as an archive nor pushed to `/tmp`.

### One image for every flash size

The kernel is built for the largest supported flash, so the whole chip is
addressable, and flashed with the smallest (8 MB) table, which is valid on any
larger chip. On first boot the loader reads `esp_flash_get_physical_size()` (not
`esp_flash_get_size()`, which an 8 MB configuration clamps), writes the matching
table at 0x8000, checks it with `esp_partition_table_verify()`, reads it back
and restarts. The tables differ only in `storage`'s size, and they are carried
as byte arrays generated from the CSVs, so the loader needs no table format
knowledge.

Writing the table takes `CONFIG_SPI_FLASH_DANGEROUS_WRITE_ALLOWED=y` in the
loader. Under the default `..._ABORTS`, IDF turns a write to the table region
into `abort()`, and the board reset in a loop with no message.

The board identity is the target and PSRAM, with flash size deliberately absent:
`s3-r8` (octal) and `s3-r2` (quad) on the S3, plain `s31` on the S31, whose one
PSRAM mode is sized at run time.

### The loader

- Built with `-Os`, asserts off, nano printf and no error names. `-flto` does not link (IDF's asm stubs lose
  `xt_unhandled_exception`).
- It logs at INFO, a banner and a line per decision. It runs for about a second
  and reboots, so only someone watching UART sees them, which is exactly when
  they matter. A silent first version hid a mount failure.
- It mounts the rootfs at `/fs` and reads images as `/fs/boot/<name>` (or `/fs`
  plus a queued path): IDF's VFS refuses a one-character prefix, so it cannot
  mount at `/`.
- `CONFIG_LITTLEFS_OBJ_NAME_LEN` is 64 in both builds, matching the image's
  `--name-max=64`. littlefs refuses only an image whose `name_max` is larger
  than the mounter's, so the loader's value must never drop below the kernel's.
- It needs no TLS and never writes `/boot`. Downloads happen in the running
  kernel.
- It has its own version (`loader/version.txt`), is in both first-flash images,
  and is flashed by cable; an OTA release never carries it.

### Versions, and what counts as an update

`version.txt` is the one version. IDF puts it in the app descriptor, and
`espix_kernel`'s CMakeLists generates `espix_version.h` from it for the shell.
`espix_build_id()` is the nine-hex content hash, so:

    $ uname -a
    espix esp32s3-cb5d74 0.4.1 #acad9bd8d ESP32-S3 ESP-IDF v6.1.1
    $ uname -v
    #acad9bd8d

A release build shows `#1` in the build field, as Linux does, and motd shows
`espix 0.4.1` rather than `espix 0.4.1+<hash>`. `tests/run.sh` compares
`uname -v` with the hash read out of `espix.bin` at 0xB0.

`espix_ota_compare()` decides:

- manifest `version` newer than the device's: update;
- same `version`, different `build`: update (a rebuilt or rolling release);
- older `version`: never;
- same `version` and `build`: up to date.

A manifest's `min_version` is the oldest version that may install it directly.
The same-version rule suits a pre-1.0 project that rebuilds often; a release
asset rebuilt in place is offered once to every device on that version. A
`channel=stable|dev` setting could gate it when releases freeze.

## Releases

### Publishing

`make release` tags `v<version.txt>`, rebuilds as a release, and publishes with
`gh`. The tag comes first because `espix_kernel`'s CMakeLists checks for the
exact tag on a clean tree to call it a release; it is deleted again if the build
fails. `make release-all` loops the targets and is the usual way to cut one;
running `make release` once per target reaches the same release.

One build covers every flash size of a PSRAM configuration, so assets are named
for the model:

    espix-s3-ota.bin       the kernel, for remote updating        (likewise s31)
    espix-s3-minimal.bin   first flash, no rootfs (the kernel formats one)
    espix-s3-full.bin      first flash, with the stock apps
    espix-ota.json         one manifest for every board

`tools/ota-manifest.sh` writes one board's entry from the build;
`tools/ota-merge.py` merges every target's entry present in the tree and
rewrites each `url` to the tag being released; `tools/release-notes.py`
regenerates the body from the merged manifest on every run, so a release that
gains a board gains its notes.

### The manifest

```
{
  "format": 1,
  "boards": {
    "s31": {
      "version": "0.4.1",
      "build": "26ea8a3ab",
      "sha256": "<SHA-256 of espix-s31-ota.bin>",
      "chip": "esp32s31",
      "url": "https://github.com/RoanBrand/espix/releases/download/v0.4.1/espix-s31-ota.bin"
    }
  }
}
```

The device reads its own board's entry, so an asset name never encodes the flash
size and a new target adds an entry. `build` is read from the image's descriptor
by the script, so it cannot disagree with what the device will report. An
optional `min_version` is honoured.

One small GET answers "is there anything new?"; the image is fetched only when
there is. Downloads go through `espix_net_fetch()` (`esp_http_client`), the
same path as `fetch`, with its redirect, space and hash rules.

### GitHub as the repository

Constant asset names are what make `releases/latest/download/<asset>` resolve
without the API.

- **Two redirects:** `latest/download/<asset>` answers 302 to
  `releases/download/<tag>/<asset>`, which answers 302 to
  `release-assets.githubusercontent.com` with a signed URL valid for about an
  hour. The fetch follows up to five redirects.
- **No API call**, which avoids the unauthenticated limit of 60 requests an hour
  per IP. The integrity path is the digest in the manifest.
- **TLS:** `github.com` chains to USERTrust ECC; the asset host's chain runs
  through Let's Encrypt's `ISRG Root YR`, served cross-signed by `ISRG Root X1`.
  Both roots the device needs are in IDF's full bundle, but **`ISRG Root YR`
  itself is not**: if GitHub stops sending the cross-signed certificate, the
  bundle must be updated or the host pinned. The symptom would be a "Failed to
  verify certificate".
- Validity dates are not checked (`CONFIG_MBEDTLS_HAVE_TIME_DATE` is off), so a
  device with no clock can still update.
- GitHub serves HTTP/1.1, all `esp_http_client` speaks. Limits are 1000 assets
  per release and 2 GiB per file.

## Decisions and limits

### Decisions

- **One kernel slot and a loader, not A/B.** The kernel gets the space two slots
  would share (4.5 MiB rather than about 2 MiB each), and the loader can
  provision the partition table before any kernel runs. A/B would always have
  room for the next image; the loader design depends on rootfs space.
- **The device pulls; nothing listens.** IDF ships no network push protocol
  (`native_ota_example` is a client, `otatool.py` is serial, `espota.py` is
  Arduino's). A firmware-rewriting listener would be the most dangerous code in
  the system, so the developer push is SSH, which is already authenticated and
  encrypted. An ArduinoOTA-style listener for PlatformIO is deliberately not
  planned; if ever wanted, it goes behind an option that defaults off.
- **State is text where a user looks**: the check's verdict in
  `/var/lib/espix/update`, the configuration in `/etc/espix.conf`. The boot
  roles are in NVS because they must survive the rootfs.
- **One version**, `version.txt`, in the descriptor and the shell alike.

### Limits

- **Only the kernel updates.** A release that changes files under `/bin` or
  `/etc` does not reach a device by OTA. A rootfs image or a tarball the release
  also applies is where that would go.
- **No signing.** TLS authenticates the server and the hash the bytes; nothing
  proves who built the release. `CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT` with
  `CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT` gives signed images without
  the Secure Boot eFuse commitment, and is the cheap half to consider.
- **A full rootfs loses the rollback target** ([Space in `/boot`](#space-in-boot)).
- **Not covered by the suite:** table provisioning, the fail-to-confirm-then-
  restore cycle, and the retention and `--rollback` policy. All have run on
  hardware by hand, as have a full GitHub download, check, queue, install and
  confirm.

### Open

- Signed images, and when.
- Rootfs updates.

## Sources

Claims not from the ESP-IDF checkout or a measurement on the board:

- Ubuntu piboot A/B:
  https://ubuntu.com/hardware/docs/boards/explanations/piboot-ab/
- GitHub `/releases/latest/download/<asset>`:
  https://docs.github.com/en/repositories/releasing-projects-on-github/linking-to-releases
- GitHub API rate limits:
  https://docs.github.com/en/rest/using-the-rest-api/rate-limits-for-the-rest-api
- Release asset limits:
  https://docs.github.com/en/repositories/releasing-projects-on-github/about-releases
- ESP-IDF OTA and partition tables:
  https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-reference/system/ota.html
