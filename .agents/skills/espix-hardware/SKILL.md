---
name: espix-hardware
description: Facts about the ESP32-S3, S31 and P4 and about ESP-IDF v6.1.1 that are easy to get wrong - memory, caches, DMA, flash, interrupts, USB, Ethernet, graphics - with where each can be checked. Use before touching a driver, a pin, DMA, flash or a new chip.
---

# Hardware and ESP-IDF

**Do not write hardware facts from memory.** Models mix up the ESP32 family constantly. Check in this order, and name your
source in the report:

1. IDF's source, the version espix uses: `eval "$(tools/idf.sh --env)"; echo $IDF_PATH`.
   What a chip has is in `components/soc/<chip>/include/soc/soc_caps.h`; its registers are in `components/soc/<chip>/`.
2. The chip's datasheet and technical reference manual (TRM). Several of the S31's chapters are not published.
3. A measurement on the board.

[docs/UPSTREAM.md](../../../docs/UPSTREAM.md) lists the faults we found in IDF. Look there before you fight one.
`git -C $IDF_PATH log v6.1.1..origin/release/v6.1 -- components/<x>` shows fixes that came later.

## The chips

| | S3 | S31 | P4 (planned) |
|---|---|---|---|
| cores | 2 Xtensa, 240 MHz | 2 RISC-V, 320 MHz | 2 RISC-V, 400 MHz; 360 on chips before revision 3 |
| MMU for programs | no | yes, Sv32 | no; PMP can protect ranges |
| PSRAM | 2 to 16 MB, often none | in the chip; 16 MB on Espressif's board | in the chip, 16 or 32 MB |
| WiFi, Bluetooth | WiFi 4, BLE | WiFi 6, BLE and Classic, Thread, Zigbee | none: a second chip has it |
| Ethernet | no | gigabit | 100 Mbit |
| USB host | full speed, 12 Mbit/s | high speed, 480 Mbit/s | both |
| graphics hardware | none | PPA, 2D-DMA, JPEG | the same, and MIPI DSI for screens |
| floating point | `float` only | `float` only | `float` only |
| kernel runs from | PSRAM: this board's flash cannot pause an erase | flash | to be decided |

## Caches and DMA

- **DMA does not see the cache.** Before hardware reads a buffer: write it back (`ESP_CACHE_MSYNC_FLAG_DIR_C2M`). After
  hardware has written one: invalidate it (`..._DIR_M2C`).
- **A buffer that hardware will write must not have unwritten cache lines**, and one from `calloc()` has: write it back once
  before the first use. Otherwise the cache drops zeros on top of the hardware's data, some of the time.
- Address **and** size are whole cache lines, or a neighbour's data is damaged. Ask for the line size
  (`esp_cache_get_line_size_by_addr()`); `espix_memalign()` rounds the size up.
- Descriptors of a DMA are always in internal RAM. Buffers may be in PSRAM only if the peripheral can:
  `SOC_*_PSRAM_DMA_CAPABLE`. `MALLOC_CAP_DMA` alone gives internal RAM.
- Ethernet sends from internal RAM only. From PSRAM it is too late for a gigabit, and a frame in a thousand is cut off.
- On the P4 internal RAM is cached as well. "It is internal, so it needs no sync" is wrong there.

## Flash

- While flash is erased or written, it cannot be read. On the S3, code and constants in flash are then out of reach: an
  interrupt with `ESP_INTR_FLAG_IRAM` and everything it uses must be in internal RAM (`IRAM_ATTR`, `DRAM_ATTR`).
- A task whose stack is in PSRAM may not map flash while it reads it. A command that does has `.internal_stack = true`.
- An erase takes about 40 ms for 4 KB. Flash wears out: tests that write a lot use `/dev/shm`, or a USB stick.
- The bootloader, the partition table and `loader/` decide whether a board starts. Do not touch them without being asked.

## Interrupts and the RISC-V chips

- In an interrupt: no `malloc`, no lock, no log, only calls that end in `FromISR`. From a task never use those.
- On the S31, never turn interrupts on, and never wait, inside an exception handler. A second exception then stops the core
  for good, without a message.
- Every trap ends with its own `mret`.
- Only core 1 of the S31 has the PIE instructions (128-bit SIMD). A task that uses one is tied to that core.
- On the S31 a user program's `amo*` instructions are not atomic against the other core. Use LR/SC, which `espix-cc` does.
- Code built outside IDF takes IDF's `-march` and its `-mno-cm-popret`. Without the second, locks hang.

## USB

- A class driver's callback must not wait for a transfer of its own: nothing would deliver it.
- **Espressif's host stack has no split transactions**: a keyboard or mouse (low or full speed) behind a high-speed hub is
  refused on the S31, and will be on the P4. Straight into the board it works, and so does all of it on the S3.
- The S3 has 8 channels, and a hub, a stick and a keyboard use most of them.

## Graphics hardware (S31, P4)

- PPA, 2D-DMA and the JPEG codec share one DMA: take `espix_dma2d_take()` first, for a limited time.
- It can hang. Everything that waits for it has a time limit and a way to go on in software (`draw_hw.c`).
- It is worth starting for large areas only. `docs/GRAPHICS.md` has the measurements.

## Networks

- 40 sockets for the whole board, and no swap: a server that opens one for each request starves SSH.
- Measure speed with nothing else running, and with `scp` of several MB many times, not with one short test.

## A new chip or board

- A difference between modules is a file in `boards/`; between chips, `sdkconfig.defaults.<chip>` and `partitions/`.
- Code asks for a property (`SOC_PPA_SUPPORTED`, `CONFIG_SPIRAM`, `CONFIG_ESPIX_UMODE`), never for a chip's name.
- QEMU emulates part of a chip: processor, memory, flash, serial port. That it starts there does not show that it starts on a
  board, and never that a driver works. Say in the report which of the two you used.

**P4, from other projects' notes, not yet tried by us**: images for chips before and after revision 3 do not run on each
other (`CONFIG_ESP32P4_SELECTS_REV_LESS_V3`); no flash auto-suspend, and no flash at 120 MHz; long Ethernet frames cannot be
sent from PSRAM at all; the LT8912B HDMI chip wants its I²C at 100 kHz and pixels in RGB888.
