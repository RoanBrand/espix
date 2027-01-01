# Defects in what espix builds on

Bugs and gaps in ESP-IDF, its components and the toolchain. Each entry says what
is wrong, what espix does about it, and what the fix upstream would be, so a
workaround can be deleted when that fix lands. espix's own bugs are in
[KNOWN-ISSUES.md](KNOWN-ISSUES.md). Behaviour that is documented and only
surprising is in [ARCHITECTURE.md](ARCHITECTURE.md#platform-rules).

Checked against ESP-IDF v6.1.1 and the esp-15.2.0_20251204 toolchains.

## Contents

- [ESP-IDF: networking](#esp-idf-networking): the Thread library's
  `struct netif`, lwIP's client-data slots, buffers in internal RAM, the lock
  around lwIP's shortest steps, the bridge's IPv6, and the DHCP server's DNS option.
- [ESP-IDF: FreeRTOS](#esp-idf-freertos): an idle core beside a busy one.
- [ESP-IDF: crypto](#esp-idf-crypto): the core-dump SHA lock, PSA's PBKDF2 and
  `psa_hash_clone()`.
- [ESP-IDF: libc, VFS and POSIX](#esp-idf-libc-vfs-and-posix): `chmod`, signals,
  `setvbuf`, 32-bit `off_t` and `adjtime()`.
- [ESP-IDF: FatFs](#esp-idf-fatfs): mounting without a path, `FF_USE_LABEL`,
  64-bit sectors, and `readdir` errors.
- [ESP-IDF: drivers and Bluetooth](#esp-idf-drivers-and-bluetooth): the 2D-DMA
  reset spin, DMAs left running across a restart, the S31's boot after
  an EN-pin reset, and A2DP on the S31.
- [USB host](#usb-host-usb-and-usb_host_msc)
- [USB device](#usb-device-esp_tinyusb)
- [Partition tables](#partition-tables-esp_ext_part_tables)
- [Line editing](#line-editing-esp_linenoise)
- [App loading](#app-loading-elf_loader-210)
- [LittleFS](#littlefs-joltwallet)
- [ext4](#ext4-lwext4)
- [SMB](#smb-libsmb2)
- [LVGL](#lvgl-960)
- [Toolchain](#toolchain)

## ESP-IDF: networking

### The prebuilt border-router library fixes `struct netif`, and nothing checks it

The S31's prebuilt `libopenthread_br.a` is compiled against lwIP's
`struct netif` as Espressif's own configuration lays it out. The layout moves
with `CONFIG_LWIP_NUM_NETIF_CLIENT_DATA`, `CONFIG_ESP_NETIF_BRIDGE_EN` and DHCP's
address-conflict check. A project that changes any of them builds and runs with
every field the library touches shifted. The library carries the offsets it
expects (`esp_openthread_check_netif_*_offset()`), but nothing calls them. On
espix this showed as "Failed to get LL address, error: Invalid If index" every
few seconds, and as the library's NAT64 netif overrun by 8 bytes.

The library has three more requirements:
- picolibc, because it references a TLS `errno` and so does not link against
  newlib;
- `LWIP_IPV6_NUM_ADDRESSES=12`;
- `LWIP_NETIF_STATUS_CALLBACK`, which `ESPIX_THREAD_BORDER_ROUTER` selects.

**espix:** `tools/patch-lwip.py` gives every build the four client-data slots
the library expects (see the next two entries). `espix_thread.c` asserts the
offsets at compile time ([THREAD.md](THREAD.md#10-the-prebuilt-librarys-struct-netif)).
**Upstream:** run those checks at build time, or make the border router depend
on the layout it was built with.

### lwIP reserves a client-data slot for ACD that nothing uses

`lwip/netif.h` adds `LWIP_NETIF_CLIENT_DATA_INDEX_ACD` whenever `LWIP_ACD` is on,
which DHCP's default ARP check turns on. Nothing reads it, because `acd.c` keeps
its state in `netif->acd_list`. Every netif carries a dead pointer.
**espix:** `tools/patch-lwip.py` removes it. `tools/lwip-netif-client-data.patch`
is the diff against IDF's lwIP; upstream lwIP is not checked.

### lwIP's bridge takes a client-data slot to find its own ports

`bridgeif.c` stores each port's record in the port netif's client data, only so
that `bridgeif_input()` can find it. The bridge already keeps its ports in an
array of at most `BRIDGEIF_MAX_PORTS`, so a search finds the same record without
growing every netif. **espix:** the same patch.

### Network buffers take internal RAM that PSRAM could hold

In v6.1.1 the Ethernet DMA's buffers, the packets it has received and the storage
of every socket's queue are in internal RAM, whatever
`CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP` says. A 64 KB TCP window needs queues of
64, and a gigabit burst thirty whole frames.
**espix:** `tools/patch-idf.py` applies upstream's `CONFIG_ETH_DMA_USE_PSRAM`
(`esp_eth-psram.patch`), and two small ones: received packets in PSRAM
(`eth-psram-tx.patch`), and a queue's storage, but not its lock
(`lwip-mbox-psram.patch`).
**Upstream:** the first is on `release/v6.1` after v6.1.1 (`2e61056dbc`); the other
two are not filed.

### Ethernet cuts frames short with its buffers in PSRAM (S31)

`CONFIG_ETH_DMA_USE_PSRAM` moves the transmit buffers too. The MAC starts to send
before it has a whole frame, as its FIFO is too small for one, and at a gigabit
PSRAM that is busy can be too late: one frame in a thousand ended in an underflow
(TDES0) during an `scp` from the board, and a download could stop for minutes.
Nothing reports it.
**espix:** transmits from internal RAM (`eth-psram-tx.patch`).
**Upstream:** not filed. PSRAM for the receive side only, and the underflows counted.

### lwIP's shortest steps are guarded by a mutex

lwIP protects what takes a few instructions, a reference count or a look into the
socket table, with `sys_arch_protect()`, and says it is to be fast. IDF's takes one
FreeRTOS mutex for all of it. On the S31 that is some 2,000 cycles each time, and a
packet passes it about ten times: a `recvfrom()` that found nothing took 39 us, 30
of them for this. Nothing inside blocks.
**espix:** a spinlock (`lwip-protect-spinlock.patch`, applied by
`tools/patch-idf.py`). That `recvfrom()` takes 20 us, one with a packet 56 instead of
88, and TCP from the S31 went from 83 to 97 Mbit/s.
**Upstream:** not filed; the same change.

### IDF's bridge defaults leave out IPv6 autoconfiguration

`ESP_NETIF_INHERENT_DEFAULT_BR()` lacks `ESP_NETIF_DEFAULT_IPV6_AUTOCONFIG_FLAGS`,
which the Ethernet and WiFi STA defaults have. Once its ports are enslaved, the
bridge is the interface that holds the address, so a bridged board gets no SLAAC
address. **espix:** `components/espix_net/bridge.c` adds the flag.

### The DHCP server always advertises itself as a DNS server

In `lwip/apps/dhcpserver/dhcpserver.c`, the DNS option block has an `else` that
emits the option with the server's own address when no DNS server is set. So
`dhcps_dns = 0`, documented as "do not offer DNS", means "offer myself". Two
calls each return `ESP_OK` and land in that `else`:
- clearing `OFFER_DNS` through `esp_netif_dhcps_option()`;
- zeroing the address with `esp_netif_set_dns_info()`.

Measured: a macOS client still records `domain_name_server: {192.168.7.1}`. The
router option, suppressed by the same mechanism, is absent from the same packet.

So `usb0` in server mode tells the computer to resolve names at an address with
no resolver. Linux and macOS scope that resolver to the interface, which keeps
the damage small.
**espix:** no workaround is possible. `components/espix_net/usb_ncm.c` marks
where the suppression would go.
**Upstream:** a value that means "offer nothing".

## ESP-IDF: FreeRTOS

### A task that wakes interrupts a busy core, though the other is idle

`prvIsYieldRequiredSMP()` (`FreeRTOS-Kernel/tasks.c`) looks at the core it runs on
first. If the woken task is more important than that core's, it runs there, and the
other core is considered only if not. So a program that hands lwIP a packet is put
aside by lwIP's own task and waits for it, while the other core has nothing to do: a
program that did only this got 68% of a core, with a quarter of both idle.
**espix:** a task that may run on either core gets the idle one
(`freertos-idle-core.patch`, applied by `tools/patch-idf.py`), and a second one that
wakes before that core has switched is judged as before. With it Tailscale on the S31
went from 10.8 to 12.6 Mbit/s.
**Upstream:** not filed. Their comment there has it as a "Todo" (IDF-5772).

## ESP-IDF: crypto

### `esp_core_dump_image_check()` drives the SHA peripheral with no lock

espcoredump checksums with the ROM SHA on every target but the ESP32
(`core_dump_sha.c`). `ets_sha_enable()` resets the peripheral and
`ets_sha_disable()` turns it off, and neither takes a lock. That is right on the
panic path. It is wrong for three calls that ordinary tasks make:
- `esp_core_dump_image_check()`
- `esp_core_dump_image_get()`
- `esp_core_dump_get_summary()`

When one of them runs during another task's SHA operation, that task reads back
an all-zero digest. The fault-injection guard in `sha_hal_read_digest()` then
aborts.

Seen on the S3, from a `coredump` health check running beside SSH logins
(PBKDF2): one `sshd:conn` task in `sha_hal_read_digest()`, another in
`esp_core_dump_image_check()`. Any app that calls these from a task while TLS or
a password hash runs is exposed.

**espix:** takes `esp_crypto_sha_aes_lock_acquire()` around every espcoredump
call that verifies an image (`components/espix_fault/coredump.c`). The ROM SHA
never takes the lock, so this cannot deadlock.
**Upstream:** take that lock when not on the panic path, or use the mbedtls port
at runtime.

### A core-dump check leaves the crypto hardware on the crystal (S31)

`core_dump_sha256_start()` (`core_dump_sha.c`) selects the 40 MHz crystal as the
crypto clock, for the panic path, and nothing selects the 240 MHz PLL again.
With `CONFIG_ESP_CRYPTO_CLK_ON_DEMAND` off, `esp_crypto_common_clk_enable()` has
set it once and will not a second time. So with a dump stored,
`CONFIG_ESP_COREDUMP_CHECK_BOOT` slows every later crypto operation: 20,000
iterations of PBKDF2 took 473 ms instead of 268, an X25519 agreement 141 instead
of 94. `release/v6.1` still does it.

**espix:** selects the PLL again after its own check, which follows IDF's
(`components/espix_fault/coredump.c`).
**Upstream:** put the clock back in `core_dump_sha256_finish()`.

### PSA's PBKDF2 re-derives the HMAC key on every iteration

`psa_key_derivation_pbkdf2_generate_block()` (`tf-psa-crypto/core/psa_crypto.c`)
calls the one-shot `psa_driver_wrapper_mac_compute()` with the raw password on
every iteration. Each iteration therefore rebuilds the HMAC key schedule (ipad
and opad) before its two compressions. That is about twice the hashing, plus a
driver setup and teardown. Mbed TLS's own `mbedtls_pkcs5_pbkdf2_hmac_ext()`
prepares the key once.

Times for 20,000 iterations of PBKDF2-HMAC-SHA256 on the S3 at 240 MHz. All six
paths give identical output.

| Path | Time |
|---|---|
| `psa_key_derivation_*`, hardware SHA | 2030 ms |
| `psa_key_derivation_*`, software SHA | 1936 ms |
| `mbedtls_pkcs5_pbkdf2_hmac_ext()`, hardware SHA | 1675 ms |
| `psa_hash_clone()` of prepared states, hardware SHA | 1116 ms |
| `mbedtls_sha256_*`, software, no allocation | 919 ms |
| The SHA peripheral directly, lock batched | **223 ms** |

Software SHA beating hardware shows that hashing is the smaller part of the
cost. The rest is per-operation driver overhead, including an allocation per
hash (see the next entry).

**espix:** `components/espix_auth/auth.c` absorbs ipad and opad once and keeps
both SHA-256 states. For each hash it resumes the peripheral from them, using
three calls from `sha/sha_core.h`:
1. `esp_sha_write_digest_state()`
2. `esp_sha_block()`
3. `esp_sha_read_digest_state()`

It takes the SHA/AES lock once per 64 iterations, so WiFi's AES work does not
wait behind a login. At init it checks itself against the first test vector in
RFC 7914 §11.
**Upstream:** hold one `psa_mac_sign_setup()`/`update()`/`sign_finish()`
operation across the iterations. Mbed-TLS #7801, cited in a comment just above
the loop, is a different quirk in the same function.

### `psa_hash_clone()` allocates, and the API does not read that way

In `psa_crypto_driver_esp_sha.c`, `esp_sha_hash_setup()` and
`esp_sha_hash_clone()` each `heap_caps_malloc()` a DMA-capable internal-RAM
context, freed at finish. The equivalent `mbedtls_sha256_clone()` is a plain
assignment. On a part where internal DMA RAM is the binding limit, that is 40,000
hidden allocations per password check, and about 200 ms of the table above.
espix no longer goes through this path. It is still worth reporting, because no
caller can see the allocation from the API.

## ESP-IDF: libc, VFS and POSIX

### `chmod`: the VFS has no slot for it, and libc's does nothing

`esp_vfs_fs_ops_t` has `truncate`, `ftruncate` and `utime`, but no `chmod`. A
filesystem that could store a mode therefore cannot be told one. IDF's own
`test_vfs_access.c` says this needs "f_chmod support to be implemented in VFS".

Meanwhile `esp_libc/src/realpath.c` defines `chmod()` as `return 0`, so that
`std::filesystem` does not throw. A no-op that reports success cannot be
detected, while one that fails with ENOSYS can. `getcwd()` always answering `"/"`
is the same trap. `chdir()` at least fails with ENOSYS.

**espix:** `espix_fs_chmod()`. An app's `chmod` syscall reaches it
(`abi_fs.c`), never libc's version.

### An atomic store is lost to an emulated change (ESP32-S3)

`CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND` compiles with
`-mdisable-hardware-atomics`, so read-modify-writes call `esp_libc`'s versions,
which hold a spinlock for a word in PSRAM. The compiler still writes
`__atomic_store_n()` and `__sync_lock_release()` as a plain `s32i`. One that lands
between the read and the write of the other core's emulated change is overwritten.
With one thread storing and another adding, 36,000 to 73,000 of 100,000 stores were
lost, and a spinlock released by a store deadlocked within seconds.
**espix:** an app is compiled with `-fno-inline-atomics` as well, and its stores are
exchanges (`user/libespix/atomic.c`).
**Upstream:** add `-fno-inline-atomics` beside the other option; `esp_libc` has the
functions it calls.

### Signal vocabulary with no machinery, including one function that lies

Under picolibc, IDF 6.1's default libc:
- `signal()` and `raise()` are picolibc's: a handler table within one program,
  with no delivery between tasks.
- `kill`, `sigaction`, `sigprocmask`, `sigsuspend`, `sigpending`, `pause`,
  `alarm`, `killpg`, `pthread_kill` and `nanosleep` are declared but not defined
  anywhere. Code that uses them compiles, then fails at link.
- `pthread_sigmask()` returns success and does nothing (`esp_libc/src/pthread.c`),
  so that external libraries link.
- `pthread_cancel()` returns ENOSYS. This one is documented.

IDF's `components/rt` (FreeRTOS-Plus-POSIX) looks like a POSIX layer, but holds
only `mqueue`, and upstream never implemented signals either.
**espix:** all of it is implemented in `components/espix_proc/abi_signal.c` and
published to apps under the POSIX names.

### picolibc's `getline()` does not say when a file ends

`getdelim()` (`tinystdio/getdelim.c`) returns 0 at the end of a file, where POSIX has
-1, so `while (getline(...) != -1)` never ends. A line exactly as long as its buffer
has its NUL written one byte past it, and a last line without a newline has none.
**espix:** `tools/picolibc-getdelim.patch`.

### picolibc's `long double` functions call themselves on RISC-V

`libm/machine/riscv` has `tanl()` as `return __builtin_tanl(x)`, and 52 more like it. gcc has nothing for
them but a call to `tanl()`, so each runs until the stack is full. They hide the real ones in `libm/ld`.
And `__ldtoa_engine()` adds its half one digit too far down, so `%Lg` cuts off where it should round.
**espix:** `tools/picolibc-long-double.patch`; and `user/libespix/ldmath.c`, since the real `sinl()`, `powl()`
and so on take 80 KB.

### picolibc's `clock()` counts in hundredths of a second

It adds up what `times()` says, while `CLOCKS_PER_SEC` is a million.
**espix:** `user/libespix/time.c` has its own.

### picolibc's `setvbuf()` does nothing to a `funopen()` stream, and says it worked

picolibc's `funopen()` gives each stream a `BUFSIZ` (128-byte) buffer.
`__bufio_setvbuf()` (`tinystdio/bufio.c`) returns 0 without touching a stream
whose buffer size is already set. IDF's wrapper
(`esp_libc/src/picolibc/bufio_setvbuf.c`) then frees its own unused buffer. So
`setvbuf(f, NULL, _IONBF, 0)` succeeds and the stream stays buffered.
**espix:** an app's terminal read goes to the tty itself
(`components/espix_proc/umode_sys.c`), so ncurses sees every byte of an escape
sequence. The kernel's other `setvbuf()` calls on `funopen()` streams still do
nothing.

### `off_t` is 32 bits, and no Kconfig changes it

`off_t` is a 32-bit `long`, and IDF 6.1 has no option to widen it. A file or
device over 4 GiB cannot be reported or seeked.

**espix** follows glibc's large-file scheme, without patching the toolchain:
- `cmake/offt64.cmake` force-includes `cmake/offt64.h` into every C and C++
  translation unit of the firmware and every app. (Not assembly, which would try
  to read the header as instructions.) The header declares a 64-bit `off_t`
  before the toolchain's headers do; they guard theirs with `_OFF_T_DECLARED`.
  If a toolchain renames that guard, `_Static_assert`s in
  `components/espix_fs/fs.c` and `components/espix_kernel/kernel.c` fail.
- picolibc's internal `__off_t` stays 32 bits. The prebuilt library's callbacks
  are compiled with it: a `FILE`'s seek, `funopen`'s `seekfn`, bufio's `lseek`,
  and `fseeko`/`ftello`. Widening `__off_t` too still type-checks, but passes
  32 bits where 64 are read.
- `lseek()` is redirected to `lseek64` (`components/espix_fs/fs.c`), which goes
  straight to `esp_vfs_lseek`. The plain `lseek` symbol stays 32-bit for the
  prebuilt `fdopen()` and `fseek()`.
- esp_libc is the only component built without the force-include.
  `tools/patch-libc-offt.py` turns its `lseek` into a 32-bit function over the
  64-bit one, answering EOVERFLOW as Linux does.
  `tools/esp_libc-lseek-abi.patch` is that change, ready to send.
- `struct stat` has the same layout at either width. Every app gets the header
  through `cmake/espix-app.cmake`, and `tools/check-abi.py` fails any build that
  lacks it.

The cost on the S3: image +3648 bytes, `.bss` +1568, no IRAM. SFTP still stops
at 4 GiB ([KNOWN-ISSUES.md](KNOWN-ISSUES.md#ssh)).
**Upstream:** a Kconfig option for a 64-bit `off_t`.

### `adjtime()` overflows, silently, and defeats smooth SNTP sync

`delta->tv_sec * 1000000L` is computed in a 32-bit `long`. A first sync from 1970
is a 56-year correction, which wraps to about 35 minutes: just under the limit
meant to reject it. `adjtime()` accepts it, so `sntp_sync_time()` never falls back
to `settimeofday()`. The sync reports success and `date` still reads 1970.
**espix:** steps the clock (`.smooth_sync = false` in
`components/espix_time/time.c`).
**Upstream:** fixed on `release/v6.1` after v6.1.1 (`52fa7b19b1`).

### `select()` with no time to wait waits a tick

`esp_vfs_select()` (`vfs_calls.c`) turns a timeout into ticks and adds one, for a
timeout of zero as well, so a `select()` or `poll()` that only asks sleeps until
the next tick when nothing is ready. With a socket in the set lwIP returns at
once. The added tick also makes every other timeout up to a tick late, since how
much of the current tick has gone is not looked at.

**espix:** makes a descriptor ready before asking with no time, and asks for
the ticks left to the deadline (`espix_abi_select()`).
**Upstream:** skip the wait for a zero timeout.

## ESP-IDF: FatFs

### FatFs cannot be mounted without registering a path

`esp_vfs_fat_*_mount()` ends in `esp_vfs_register_fs()`, so every FatFs mount is
also a prefix in the namespace. That prefix outranks a VFS that owns the
namespace and checks permissions, so paths under it skip those checks. The ops
tables are file-scope statics, and the context is built inside
`esp_vfs_fat_register()`, so a caller cannot separate the two.

**espix:** `tools/esp_vfs_fat-ctx.patch` makes three changes:
- lifts `fat_ctx_create()` out of `esp_vfs_fat_register()`;
- adds `esp_vfs_fat_ctx_create()` and `esp_vfs_fat_ctx_free()`, which build and
  free a context registered nowhere;
- adds `esp_vfs_fat_get_ops()`, which hands out the ops tables.

`tools/patch-fatfs.py` applies the patch at build time. fatfs is a built-in
component, so no registry version can override it. The declarations go in
`vfs/vfs_fat_internal.h`, because naming `esp_vfs_fs_ops_t` in `esp_vfs_fat.h`
would make fatfs depend on `vfs` publicly. That is a choice for upstream to make.
See [USB-HOST.md](USB-HOST.md#mounting).

### `open()` ignores `O_TRUNC` without `O_CREAT`

`fat_mode_conv()` (`fatfs/vfs/vfs_fat.c`) maps the pair to `FA_CREATE_ALWAYS` and
has no case for `O_TRUNC` alone, so a file opened to be overwritten keeps what is
past the new end.

**espix:** truncates the open file itself, on every filesystem
(`espix_node_open()`).
**Upstream:** `f_truncate()` after such an open.

### `FF_USE_LABEL` is a bare symbol, and exFAT is what compiles the line using it

`ffconf.h` has `#define FF_USE_LABEL CONFIG_FATFS_USE_LABEL`, and `sdkconfig.h`
defines only the options set to `y`. With the option off, `FF_USE_LABEL` names an
undeclared identifier. `ff.c` uses it in C (`if (FF_USE_LABEL && vol)`), inside a
block that only exFAT compiles, so the build fails.
**espix:** `tools/patch-fatfs.py` adds an `#ifndef CONFIG_FATFS_USE_LABEL`
fallback.
**Upstream:** `default y` on the option, or that guard.

### `FF_LBA64` stops at the disk dispatch

With `FF_LBA64`, which needs exFAT, FatFs computes sector numbers as a 64-bit
`LBA_t`. But `ff_diskio_impl_t` in `diskio_impl.h` declares `read` and `write`
with a `uint32_t` sector. `ff_disk_read()` passes its `LBA_t` through that
pointer, and the compiler narrows it silently. Beyond 2 TiB (2^32 sectors of
512 bytes), a read succeeds but returns data from the wrong place.

**espix:** `tools/patch-fatfs.py` gives the struct a `DISKIO_SECT` type: `LBA_t`
with `FF_LBA64`, `DWORD` without. It declares each backend with that type, so a
mismatch becomes a build error. `diskio_bdl.c` also widens its
`GET_SECTOR_COUNT` store. `diskio_sdmmc.c`, `diskio_wl.c` and `diskio_rawflash.c`
still narrow, because the APIs under them take 32-bit sectors; espix registers
none of them.
**Upstream:** declare the sector parameter as `LBA_t`.

### A failed `readdir` and the end of a directory are the same NULL

This is not a defect. FatFs reports `FR_DISK_ERR` and IDF sets `errno`, but POSIX
`readdir()` returns NULL for both an error and the end of the directory. On a
failing exFAT walk, `ls` once listed 13 entries of 19, with no error.

The fix is to clear `errno` immediately before each `readdir()` call, with
nothing in between. Clearing it once before the loop misses the value `opendir()`
leaves. Clearing it after the NULL check does not work either: each entry's
`stat()` overwrites it. espix treats `ENOSYS` as "this filesystem has no
readdir", not as a failure.

## ESP-IDF: drivers and Bluetooth

### A JPEG operation can wedge the 2D-DMA, and the next one spins in a reset

Twice on the S31, a JPEG decode through `driver/jpeg_decode.h` stopped in
`dma2d_hal_rx_reset_channel()`, called from `dma2d_connect()` in
`jpeg_dec_transaction_on_picked`. The reset polls a register forever, until the
interrupt watchdog fires. The engine's `timeout_ms` covers the transfer, not this
reset.

Both times, an earlier JPEG job had run in the same boot, once the encoder. The
same file decodes fine from a clean boot. TRM v0.2's reset sequence waits for the
channel's reset-available bit, with no time limit given.
**espix:** cannot bound a wait inside IDF;
[KNOWN-ISSUES.md](KNOWN-ISSUES.md#crashes-and-corruption) has what it does instead.
**Upstream:** a reset that gives up, so the failure becomes a failed decode.

### A restart leaves the EMAC, USB and SD DMAs running (S3, S31)

`esp_restart()` and a panic reset only the CPUs. In v6.1.1 the S31's EMAC, USB
OTG 2.0 and SD host DMAs, and the S3's USB OTG DMA, keep running into the next
boot. On the S31 after a soft `reboot`, the EMAC's receive DMA was still on,
pointed at the old boot's descriptor ring in internal RAM, until espix started
Ethernet about 6 s later. A heap-debug build caught a received frame in freed
heap.
**espix:** `tools/patch-idf.py` applies upstream's fix to the IDF tree.
**Upstream:** fixed on release/v6.1 after v6.1.1 (1a675fde28). The script skips
itself once IDF has it; delete it when espix moves past v6.1.1.

### A restart hangs with the flash in high performance mode (S31)

With `CONFIG_SPI_FLASH_HPM_DC_ON` an XMC flash runs with a longer dummy phase, set
in the chip's volatile status register, and a restart leaves it set. The bootloader
resets the chip (`CONFIG_BOOTLOADER_FLASH_DC_AWARE`), but the S31's ROM reads the
bootloader first, prints `Invalid image block`, asserts, and waits a second for the
watchdog. Every restart, 5 of 5.
**espix:** `tools/s31-flash-restart.patch` calls `bootloader_flash_reset_chip()` last
in `esp_restart_noos_inner()`; 5 of 5 restarts and both panics tried then came back
at once.
**Upstream:** the same call there. Not reported.

### The first boot after an EN-pin reset locks up when code runs from PSRAM (S31)

After a reset that reads as a power-on, `pmu_init()` calls
`esp_ocode_calib_init()`, which v6.1.1 leaves in flash. With
`CONFIG_SPIRAM_XIP_FROM_PSRAM` it is too early to run code from there: after an
EN-pin reset the CPU locked up and reset, and the second boot skips the call. A
power cycle was seen to boot cleanly all the same.
`components/espix_kernel/linker.lf` puts the file in internal RAM.

**Upstream:** fixed on release/v6.1 after v6.1.1 (`beb039e985`). Delete the
fragment when espix moves past v6.1.1.

### An A2DP source cannot open against some sinks (issue #19130)

On the v6.1 tag, an S31 A2DP source could not open a stream to an Audioengine
HD3. It logged `OLM_LMP: acl lmp unpack failed, err:262! opcode:54`, then
`BTA_AV_FAIL_ROLE`. A soundcore Q45 worked on the same build.

v6.1.1 fixes the open, and the HD3 streams for hours. Four commits are involved:
- `0eb0ffea5`: the S31's BR/EDR power table;
- `ec6c7bea5`;
- `ca97da138`;
- `0ddb1dfe10`: restore TX/RX max slots after a role switch.

The `opcode:54` line still appears, so the report stays open.
`main/idf_component.yml` requires v6.1.1. See [AUDIO.md](AUDIO.md).

## USB host (usb and usb_host_msc)

### A client's event callback must not wait on that client's own transfers

The documented pattern, which Espressif's own example follows, calls
`msc_host_install_device()` from the MSC event callback. That callback runs
inside `usb_host_client_handle_events()`. That function is also the only place
the client's transfer completions are delivered (`_handle_pending_ep()`). So the
install waits for something only its own caller can deliver.

Nothing is logged. Each transfer waits out its 5 s timeout, and
`msc_wait_for_ready_state()` retries 50 times. On the S3 with a Samsung T9 it
took ten minutes to fail, and the next device went unreported in the meantime.

**espix:** the callback only queues the address, and a `usb:work` task does the
install; the T9 then attaches in 1.0 s. `usbscan` and `usbprobe` run from a
session task, never from `usb:host`.
**Upstream:** fix the example, and document the rule.

### `msc_host_install_device()` asserts on a device with no bulk-only interface

`extract_config_from_descriptor()` does `assert(ifc_desc)` when the device has no
interface with class 8, subclass 6 and protocol 0x50. Pointing it at a hub
therefore resets the board.
**espix:** `addr_msc_interface()` in `components/espix_usb/host.c` checks first,
and `usbprobe` says why a device is not storage.
**Upstream:** return `ESP_ERR_NOT_SUPPORTED`.

### `USB_W_VALUE_DT_INTERFACE` used where `USB_B_DESCRIPTOR_TYPE_INTERFACE` is meant

`next_interface_desc()` in `msc_host.c` filters descriptors by the constant for a
control request's wValue, not by `bDescriptorType`. Both happen to be `0x04`, so
it works today. If either changed, the driver would see no interface at all. No
workaround is needed.

### A failed SCSI write discards its sense data

When `scsi_cmd_write10()` fails, `msc_scsi_bot.c` calls
`scsi_cmd_sense(device, NULL)`, and other failed commands in the same file do the
same. The reason for the failure is fetched, then dropped: write-protected, a
UNIT ATTENTION, or a medium error. `msc_bdl_write()` logs nothing either, so a
caller gets the same error for every cause.
**espix:** none. A write failure surfaces as the errno from `fflush()` or
`fclose()`.
**Upstream:** return or log the sense data.

### A device pulled mid-transfer takes the heap with it

`usb_host_msc` has no way to stop a device's transfers and wait for the one in
flight, and its block device handle has no owner count. espix freed the handle
and uninstalled the device on detach, while a filesystem in another task was
still inside a transfer or about to start one: a pull during a write crashed the
board, three times in three, each somewhere else.

**espix:** `tools/patch-msc.py` adds `msc_host_kill_blockdev()`, which takes the
block layer's lock, so it waits out the transfer in flight, and makes every later
read and write fail with `ESP_ERR_INVALID_STATE`. `espix_usb` kills the handle
before it uninstalls the device, and frees it when the last mount gives its
reference back.
**Upstream:** not reported.

### A hub's port power cannot be switched from outside the driver

A device whose enumeration fails keeps its object in the pool and its port
disabled, and nothing retries it. Linux power-cycles that port. The host library
switches an external hub's port power inside `ext_port.c` only; the public API
has `usb_host_lib_set_root_port_power()`, which drops everything on the root
port and, behind a self-powered hub, does not reach the device's power at all.

**espix:** nothing; replug the device.
**Upstream:** not reported.

### `cache_sync_data_buffer()` passes `UNALIGNED` to an aligned writeback (P4)

In `hcd_dwc.c`, the cache syncs compile only where
`SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE` is set (the P4). On the S31 they also
compile with `CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM` (from `espressif/usb`
1.6.0), which espix leaves off. They never compile on the S3.

The synced buffer is always the URB's own: `usb_host_transfer_alloc()` allocates
it DMA-capable and cache-aligned, and `msc_bulk_transfer()` copies it to the
caller. So the caller's alignment does not matter. The defect is that the OUT
path passes `ESP_CACHE_MSYNC_FLAG_UNALIGNED` to a writeback of that aligned
buffer. The flag skips the alignment check, the one that guards against the
silent corruption the cache-sync docs warn about.
**Upstream:** drop the flag, and reject unaligned syncs.

## USB device (esp_tinyusb)

### `CFG_TUD_NCM_IN_NTB_N = 2` silently truncates a transfer

`CONFIG_TINYUSB_NCM_IN_NTB_BUFFS_COUNT` accepts 1 to 6 and defaults to 3. Set to
2, `scp` of a 4 MB file from the device stopped at exactly 2,097,152 bytes, at
46 KB/s against 818 KB/s at the default. Three runs gave identical results.
Nothing is logged: the warning in `tinyusb_net.c`, "Packet cannot be accepted",
never fires. `OUT` at 2 with `IN` at 3 works fine, and that is what espix ships
(`sdkconfig.defaults`).
**Upstream:** not filed. A report first needs the same test on a stock
`esp_tinyusb` example.

## Partition tables (esp_ext_part_tables)

### A `0x00` type byte with sectors is dropped

`esp_mbr_parse()` skips any entry whose type byte is `0x00`; before 1.0.0 it
stopped reading the table there. A hybrid ISO, which is what `dd` of an Arch,
CachyOS or Ubuntu installer writes, types its large filesystem entry `0x00`, but
gives it a real start and size. That entry is dropped, and
`ESP_EXT_PART_LIST_FLAG_LOSSY` is not set. An entry should only count as empty
when it has neither a start nor a size.
**espix:** walks the four entries itself, and uses
`esp_mbr_parse_default_supported_partition_types()` only for the type table
([USB-HOST.md](USB-HOST.md#what-it-reports-and-what-it-cannot)).

### `0xEF` is not in the type table

The EFI System Partition (`0xEF`) is FAT, and every Arch, CachyOS and Windows
installer writes one, but it maps to `ESP_EXT_PART_TYPE_NONE`.
**espix:** adds the mapping.
**Upstream:** add it to `esp_mbr_utils.c`, beside `0x01`, `0x04`, `0x06` and
`0x0E`.

## Line editing (esp_linenoise)

### ENTER decrements the history length without checking it

On ENTER, and on CTRL_D at an empty line, `esp_linenoise_edit()` does
`history_length--` and then `free(history[history_length])`, without checking
that the length is above zero. At zero, it frees whatever pointer lies before the
array.

This is reachable in principle. `esp_linenoise_history_add()` refuses a
duplicate of the last entry, so an app that rebuilds the history ending in `""`
gets no placeholder for the new line. `espix_history_apply()` does that when the
user's history list is empty. espix has not found a path all the way to the
underflow, and carries no workaround.
**Upstream:** a `> 0` check.

### Dumb mode corrupts input, two ways

The terminal probe runs before any terminal is attached, and before
`idf.py monitor --no-reset` reattaches. It fails, and the instance stays in dumb
mode until reboot. Dumb mode then corrupts input:
- It ends the line one byte late (`buffer[count + 1] = '\0'`), so `df` typed
  after `whoami` runs as `dfo`.
- It drops ESC but keeps the rest of the escape sequence, so an arrow key types
  `[A`.

**espix:** calls `esp_linenoise_set_dumb_mode(false)`, whatever the probe
decided.

### No way to redraw, and multi-line refresh walks private state

The library has no redraw call. Multi-line refresh clears rows by walking up from
`max_rows_used`, which is private and reset only when `esp_linenoise_edit()`
starts. So output printed asynchronously cannot be drawn around without guessing
where the prompt is.
**espix:** ends the input line, and lets the session loop start a new one.

## App loading (elf_loader 2.1.0)

### The S31's flush writes back the cache outside the lock it then takes

On the S31, `esp_elf_arch_flush()` (`esp_elf_adapter.c`) calls
`Cache_WriteBack_All(CACHE_MAP_L1_DCACHE)` before it takes the flash lock. A flash
operation that starts in between disables the cache under the write-back. On the
S3, the same order faulted (`CacheError` in `Cache_WriteBack_Items`). elf_loader
1.3.4 fixed that by using `esp_cache_msync()` over the loaded range, but only on
the S3. No fault has been seen on the S31.
**Upstream:** the same fix on the S31.

### `esp_elf_relocate()` knows the missing symbol and will not say

The loader logs `E ELF: Can't find symbol strtok`, then returns a plain non-zero
code.
**espix:** `missing_symbol_name()` in `components/espix_proc/exec.c` reads the name
back from the kernel log ring. If the wording changes, espix falls back to its
generic message.
**Upstream:** return the name, or take a callback. When that lands, delete
`missing_symbol_name()`, `missing_sym_visit()` and `k_missing_prefix`.

## LittleFS (joltwallet)

### Nothing can reach LittleFS custom attributes

`lfs_setattr`, `lfs_getattr` and `lfs_removeattr` are public in `lfs.h`, and
meant for exactly this kind of metadata. A rename moves a file's attributes, and
removing the file drops them. The port already stores mtime as attribute `'t'`.
But none of this is reachable from outside the port:
- `esp_littlefs.c` keeps its state in a static array.
- `littlefs_api.h` is private.
- The public header hands out no handle.
- No Kconfig option or `fcntl` command exposes attributes.

Checked against 1.22.3 and upstream `master`. No other port or fork has an
attribute API either.

### Mounting and registering cannot be separated

`esp_vfs_littlefs_register()` mounts the filesystem and registers a base path in
one call. A VFS stacked on top must be the only name in the namespace; otherwise
the lower path skips its checks. IDF does the equivalent for itself:
`esp_vfs_uart_get_vfs()`, in a private header, hands IDF's console the UART
driver's ops table.

### How espix carries both

`tools/esp_littlefs-attrs.patch` adds two things:
- three attribute accessors, modelled on the port's mtime helpers and taking the
  same lock;
- `esp_littlefs_mount()`, which is `esp_vfs_littlefs_register()` without its
  final `esp_vfs_register_fs()`.

`tools/patch-littlefs.py` applies the patch to the downloaded component from a
CMake hook. espix uses 1.23.4 and still needs it. When the change lands upstream,
the script, the patch and the hook all go.

Setting an attribute with `lfs_setattr` while the file is open is safe: the
attribute survives both appending and truncating writes, tested on the device.
[littlefs#1076](https://github.com/littlefs-project/littlefs/issues/1076) asks
the same question, and is unanswered.

### `readdir()` reports no inode, and hides `.` and `..`

`esp_littlefs.c` sets `d_ino = 0`, and LittleFS exposes no file id, so espix has
no `ls -i`. The port's read loop also discards the `.` and `..` entries that
LittleFS synthesises, so `ls -a` behaves like GNU `ls -A`.

## ext4 (lwext4)

### No volume made by e2fsprogs 1.47 or later can be mounted

Current `mke2fs` sets `metadata_csum_seed` (`EXT4_FEATURE_INCOMPAT_CSUM_SEED`,
`0x2000`). Metadata checksums are then seeded from the superblock's
`s_checksum_seed`, not from the UUID. lwext4, used through
`huming2207/esp_lwext4`, seeds from the UUID inline at eight sites, and refuses a
volume with this bit with a bare `ENOTSUP`. Simply ignoring the bit would not
help, because reads verify checksums too: bitmaps, directory blocks, htree nodes
and extent tails. The first one read would fail, as if the device were broken.

**espix:** `tools/lwext4-csum-seed.patch` adds `ext4_sb_csum_seed()`, which
matches the kernel's `s_csum_seed`: `s_checksum_seed` when the feature is set,
otherwise `crc32c(~0, uuid, 16)`. The patch uses it at all eight sites and adds
the bit to the supported set.
- `s_checksum_seed` sits at offset 0x270, taken from the packed superblock's
  padding, so the struct stays 1024 bytes.
- `ext4_bg_crc16()` (legacy `GDT_CSUM`) stays seeded from the UUID, as in the
  kernel.

`tools/patch-lwext4.py` fetches the core at a pinned commit and applies the patch.
When a mount fails, `log_why_not_mounted()` in `components/espix_fs/ext.c` logs
the superblock's feature words.
**Upstream:** `gkostka/lwext4`. When the fix lands, drop the patch and its entry
in `tools/patch-lwext4.py`, and bump the pinned revisions.

The core is upstream's HEAD (b2d8fe0, 2026-11-21), not the 2022 commit
esp_lwext4's submodule records: the 2026 fixes include journal checksums written
in host byte order, which Linux and e2fsck refused to replay. The entries below
are still open at that HEAD; each is a patch in `tools/` until it lands.

### Deleting a file frees an xattr block other files share

Linux gives inodes with identical attributes one xattr block and counts them in
`h_refcount`. `ext4_fs_free_inode()` frees the block whatever the count, leaving
the other inodes pointing at a free block.

**espix:** `tools/lwext4-xattr-refcount.patch` decrements a shared block and
re-checksums it, and frees only the last reference.
**Upstream:** not reported.

### Unknown journal features are not checked

`JBD_KNOWN_INCOMPAT_FEATURES` is defined and never consulted, so a journal with
fast commits, say, would be replayed and written as if it had none.

**espix:** `tools/lwext4-journal-features.patch` refuses such a journal in
`jbd_get_fs()`, which recovery and journal start share.
**Upstream:** not reported.

### A writable mount sets the error flag as its "mounted" mark

`ext4_fs_init()` sets `EXT4_SUPERBLOCK_STATE_ERROR_FS` on a writable mount and
`ext4_fs_fini()` writes `VALID_FS` back. A volume pulled while mounted therefore
comes back to Linux as one with errors, and a clean unmount erases an error flag
Linux had set.

**espix:** `tools/lwext4-mount-state.patch` clears `VALID_FS` instead, and only
on a volume without a journal, as Linux does: a journal covers a crash itself. An
unmount restores the state the mount found.
**Upstream:** not reported.

### lwext4 never sets a time

A new inode's times are zero, and nothing updates them on a write, a link or an
unlink: the code for it is commented out, waiting for a wall clock.

**espix:** `tools/lwext4-times.patch` adds `ext4_time_source_set()`. With a
source, lwext4 stamps the times Linux does, inside the transaction already
open; without one it is unchanged. `ext.c` sets `time()` at its first mount.
**Upstream:** not reported.

### A freed metadata block is not always revoked

`jbd_trans_try_revoke_block()` skips the revoke when the running transaction owns
the block's record and no older copy is unwritten. A copy already written in
place still stays in the log until every older transaction is done, and a crash
then replays it over whatever the block holds next. With the write-back cache
held, a freed extent block reused for file data came back as an extent header
after replay, in 39 of 40 random-workload cuts (`tools/ext4-host`, `random`).

**espix:** `tools/lwext4-journal-replay.patch` revokes whenever the journal
tracks the block, as JBD2 does.
**Upstream:** not reported.

### A full journal reuses its log before the tail is on disk

When the journal fills, `jbd_journal_alloc_block()` checkpoints the oldest
transaction and moves the tail in memory, then reuses the space. The journal
superblock is not written, so on disk the tail points into overwritten log, and
a crash replays nothing while the held metadata is lost. Write-through rarely
reaches this path; with the write-back cache held, a crash after a long run lost
files every time.

**espix:** `tools/lwext4-journal-replay.patch` writes the journal superblock
when a checkpoint moves the tail, before its space is reused.
**Upstream:** not reported.

### The journal asserts that its reads succeed

`jbd_journal_flush_trans()` and the rollback in `jbd_trans_finish_callback()`
`ext4_assert()` that reading the journal's copy of a block worked, so a device
that stops answering aborts the program. `ext4_umount()` returns at a failed
superblock write and keeps the mount point.

**espix:** `tools/lwext4-io-errors.patch` counts an unreadable copy as a failed
write already counts, skips the rollback, and finishes the unmount.
**Upstream:** not reported.

### A directory listing cannot tell its end from a failure

`ext4_dir_entry_next()` returns NULL at the end of a directory and also when an
entry or a block cannot be read, so a listing that fails part-way looks like a
shorter directory.

**espix:** `tools/lwext4-dir-errors.patch` adds `ext4_dir_entry_get()`, which
returns an error code: EOK and no entry at the end, the error otherwise, reported
after the last entry that could be read. `ext4_dir_entry_next()` is kept over it.
**Upstream:** not reported.

### Creating a file makes the directories above it

Every call that creates a name goes through `ext4_generic_open2()`, which makes each
missing directory on the way, as root's and with mode 0777: `open("a/b", O_CREAT)`
without an `a` succeeds where POSIX has ENOENT.

**espix:** `tools/lwext4-create-parents.patch`: only the last name is made.
**Upstream:** not reported.

### `lwext4-generic` overflows a 128-byte path

`fs_test/lwext4_generic.c` copies `-i` into `char input_name[128]` with
`strcpy()`. macOS's fortified `strcpy()` traps on a longer path, which fails
`test_fs_test_tools` and `ci/scripts/fs-roundtrip.sh` when the build directory's
path is long. Run the round trip with a relative build directory.
**Upstream:** not reported.

## SMB (libsmb2)

From the server half of [libsmb2](https://github.com/sahlberg/libsmb2), checked
at 994bc15 (7.0.0). `components/libsmb2/patches/` has a small patch for each, none
of them particular to espix, and `tools/fetch-git.py` applies them.

- **Two information classes a server cannot answer.** It has no encoder for
  FileInternalInformation and FileEaInformation, and sends the reply empty. The
  Linux client asks for the first at every open, Windows for the second.
- **Guests who sign the mechanism list are refused.** With `allow_anonymous`, a
  client that sends a mechListMIC, as Windows and pyspnego do, has it checked
  against a session key that a guest does not have.
- **The last session setup of SMB 3.0 and 3.0.2 is not signed**, only 3.1.1's.
  Windows 10 drops the session.
- **The encryption context of a 3.1.1 reply gives the wrong length**: 8, with the
  padding counted, where it is 4. impacket refuses it. In a request the padding is
  counted on purpose, for Samba.

## LVGL (9.6.0)

### A moving pointer's hover is looked up on the default display

`indev_proc_release()` (`src/indev/lv_indev.c`) searches
`lv_display_get_default()`, not the input device's own display. espix gives every
window its own display, so hover events go to the wrong one. A second bug:
`pointer.last_hovered` is set only inside `if(last_hovered && last_hovered != obj)`.
So when nothing was hovered before a press, the pressed object never gets
`LV_EVENT_HOVER_LEAVE`. In Files, every clicked row stayed highlighted.
**espix:** `espix_lv_pointer_feed()` (`components/espix_lvgl/lvgl_port.c`) makes
the target display the default around `lv_indev_read()`.
**Upstream:** search `indev->disp`, and move the assignment out of the condition.

## Toolchain

### GCC's LR/SC-only exchange stores the `sc` status on a retry

With Zalrsc but not Zaamo, `riscv32-esp-elf-gcc` esp-15.2.0_20251204 compiles
`__atomic_exchange_n` to:

    1: lr.w  a4, (a5)
       sc.w  a0, a0, (a5)
       bnez  a0, 1b

`sc.w` writes its status into the register that holds the value to store, so a
retry stores 1. Add and compare-and-swap are correct. On the S31, threads
exchanging unique values lost or duplicated some in every run. Fixed in GCC
r16-1541 (June 2025), and backported to the vendor gcc-15 branch in January 2026.
**espix:** `user/include/espix_builtins.h` makes an exchange a compare-and-swap.
