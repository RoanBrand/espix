# Profiling and tracing

What exists for ESP32-S31, what works today, and what needs the USB-JTAG port
plugged in. This exists because the alternative -- adding timing instrumentation,
rebuilding, flashing and testing by hand -- cost far too much during the audio
work, and could not answer "which task is actually running" at all.

## Works today, no JTAG

### Per-task CPU and stack: `top` and `ps`

FreeRTOS runtime stats are already on (`CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y`,
`CONFIG_FREERTOS_USE_TRACE_FACILITY=y`), and espix already reads them:
`uxTaskGetSystemState()` in `components/espix_cmds/cmd_sys.c`, where `top` samples
`ulRunTimeCounter` twice and reports the difference per task, and `ps` reports the
one-shot share and stack high-water. This is the first thing to reach for, and it
is how the audio task was shown burning a core flat while making little progress.

    top                     # per-task CPU%, sampled
    ps                      # one-shot share, stack, priority, core

### A program's system calls: `strace`

`strace -T ./prog` writes each call with its arguments, result and time, so a port that
stops shows which call it is in, and one that fails which call failed; `syscall_123(...)
= -1 (Function not implemented)` is one espix does not have yet. `-f` follows its
children, and `-o file` keeps the lines out of its output. An IDF app calls the kernel's
functions instead, so it has nothing to show.

### Heap sampling: `heap_trace` (to add)

`CONFIG_HEAP_TRACING_STANDALONE` records every allocation and free into an in-RAM
buffer; a `heap_trace` command would start it, stop it and dump the records,
answering "who allocates, and does it come back". It needs a trace buffer, so it
belongs behind a debug config option, not in the default build.

### Cycle counting

For a focused question, `esp_cpu_get_cycle_count()` around a region is exact and
cheap; the audio engine already carries a version of this (the read/decode/feed
milliseconds). It is the fallback when the question is narrower than a profiler.

### Where the kernel's code is read from (S31)

Medians. The last two columns differ only in where the kernel is, and the last is
what espix ships. The desktop's is one 642x468 window drawn anew.

| kernel in | PSRAM | flash | flash | flash | flash | PSRAM | flash |
|---|---|---|---|---|---|---|---|
| lines, MHz | | 2, 80 | 4, 80 | 4, 120 | 4, 120 | | 4, 120 |
| compiled | `-Og` | `-Og` | `-Og` | `-Og` | `-O2` | `-Os` | **`-Os`** |
| an empty system call | 3.5 us | 3.5 | 3.5 | 3.5 | 3.2 | 3.4 | 3.4 |
| `stat` | 33 us | 55 | 45 | 38 | 42 | 39 | 39 |
| a byte through two pipes and back | 96 us | 128 | 112 | 102 | 81 | 96 | 89 |
| open, read, close | 4.4 ms | 6.2 | 5.7 | 4.8 | 4.6 | 4.2 | 4.0 |
| seven different calls in turn | 1.0 ms | 1.9 | 1.5 | 1.3 | 1.2 | 1.0 | 1.2 |
| 256 KB over the loopback | 79 ms | 129 | 100 | 92 | 78 | 68 | 77 |
| the desktop's window | 15 ms | 25 | 19 | 17 | 19 | 15 | 18 |
| PSRAM in all | 12.6 MB | 16.3 | 16.3 | 16.3 | 16.3 | 12.9 | 16.3 |
| internal RAM in all | 323 KB | 338 | 338 | 333 | 331 | | 346 |

- Video (640x352, 24 fps), Doom (41 fps), an MP3's decoder (113 ms of each second)
  and music over Bluetooth are the same from either, erases included.
- **An app's use of PSRAM gains nothing** from the kernel being out of it: a copy
  runs at 47 MB/s, and at 40 beside a busy kernel, with both. The cache is the
  limit, not the bus.
- **The caches' prefetcher** (`CACHE_L1_*_AUTOLOAD`), which IDF leaves off, halved
  the D-cache's fills and changed no time; switching its mode hung the chip once.
- The I-cache is two-way, so moving code about changes these numbers by several
  percent by itself.

### Transfer throughput: `scp` and the filesystem

A 1MB `scp` upload runs at about 78KB/s on a filesystem that has been used, and
about 195KB/s when the storage partition has just been erased. Downloads never
erase a block and stayed flat at ~355KB/s across the same runs, which is what
made the cause clear: LittleFS frees a block when a file is deleted but does not
erase it, so every later write to that block pays an erase first — and `df`
reporting 0% used says nothing about how many blocks are dirty. Moving code into
PSRAM (`CONFIG_SPIRAM_XIP_FROM_PSRAM`) raised upload to about 122KB/s by taking
the system-wide stall out of the erase; the mechanism is in
[ARCHITECTURE.md](ARCHITECTURE.md#flash).

| storage partition | upload KB/s | download KB/s | when |
|---|---|---|---|
| used | 78.3 | 356.0 | before XIP |
| freshly erased (`make flash-fs`) | 195.5 | 354.0 | before XIP |
| used again, after writing 12MB | 78.2 | 357.9 | before XIP |
| used | 121, 124 | 173, 179 | after XIP, -54 dBm |

There is **no defrag and no TRIM**: `lfs_fs_gc()` compacts metadata and populates
the block allocator, but erasing free blocks is not one of the three things its
header lists, and `esp_littlefs.h` does not expose it anyway. Nothing erases free
blocks ahead of time: `make flash-fs` replaces the filesystem with a small image,
and `mkfs storage` with an empty one.

Two traps for anyone benchmarking this. **Signal strength moves downloads and not
uploads**: going from -66dBm to -49dBm took downloads from 172 to 356KB/s and left
uploads at 78KB/s either side, so upload is device-bound and download is
link-bound, and a figure without the RSSI beside it is not a measurement. And
**upload is a flash benchmark, not a crypto or protocol one**. What the XIP move
did *not* explain is why downloads then halved, 356 → ~176KB/s; a 4MB partition
read at the same -54 dBm measured 594KB/s, so the link is not the limit and the
leading candidate is read-side dirt or fragmentation. The honest answer is that
it is not understood.

## Ports on this board

Two USB ports, and which one is which matters:

| port | device | what it carries |
|---|---|---|
| USB-UART (external chip) | \`/dev/cu.usbserial-*\` | **the console**, input and output -- UART0 |
| USB-DBG (USB-Serial/JTAG) | \`/dev/cu.usbmodem*\` | **JTAG** for OpenOCD/GDB, plus a **mirrored console output** |

The console is configured with a primary and a secondary:

    CONFIG_ESP_CONSOLE_UART_DEFAULT=y                    primary = UART0
    CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=y       secondary = output mirror

The secondary is **output-only** -- the USB-DBG port prints the boot log but
ignores typed input. That is why it looks like a console and is not one. It is
IDF's default because many S3/S31 boards expose only the USB-Serial/JTAG, so the
console appears whichever cable is plugged in; on a board with a real UART it is
redundant and can be dropped with \`CONFIG_ESP_CONSOLE_SECONDARY_NONE=y\`.

Neither port's presence changes the halt problem below: a halted CPU prints on
nothing. The two are separate USB devices, so OpenOCD and the console do not
contend at the USB level.

## Needs the USB-JTAG port

The S31 has built-in USB-JTAG, and the newer OpenOCD in the tool tree has S31
support -- `board/esp32s31-builtin.cfg` and `target/esp32s31.cfg` under
`openocd-esp32/v0.12.0-esp32-20260703`. **Watch the version**: the IDF-pinned
`20260424` in the same directory has no S31 target and `idf.py openocd` will
choose it, so point `OPENOCD` at the 20260703 binary. With no port connected
(`/dev/cu.usbmodem*` absent) OpenOCD finds the target but cannot identify it:

    Error: [esp32s31.hp.cpu0] Unsupported DTM version: -1
    Error: [esp32s31.hp.cpu0] Could not identify target type.

### 1. OpenOCD's `profile` command: not in this build

There is no gprof producer. The ESP32 OpenOCD fork dropped the upstream
`profile` command, so this fails outright:

    openocd -f board/esp32s31-builtin.cfg -c 'profile 10 gmon.out' -c shutdown
    Error: invalid command name "profile"

The toolchain still ships `riscv32-esp-elf-gprof`, but nothing writes the
`gmon.out` it would read. Sampling has to come through GDB instead, which is
the next section -- and it is the better tool anyway, because it recovers call
stacks rather than a bare program counter.

### 2. Stack sampling into a flamegraph

Better, because it yields call stacks rather than a single PC. GDB halts, dumps
every task's backtrace, resumes, and repeats; the folded stacks aggregate into a
flamegraph, the same shape as sampling profilers on Linux. The unwind comes from
DWARF, so `CONFIG_ESP_SYSTEM_USE_FRAME_POINTER` is **not** needed -- which
matters here, since frame pointers cost ~152 kB of code and do not fit in the
kernel slot.

This is `tools/jtag-profile.py`. A live capture (25 samples) confirms the
unwind: every blocked task comes back as a full symbolised stack down to
`vPortTaskWrapper` -- for example `sshd` ends
`xQueueReceive -> sys_arch_mbox_fetch -> netconn_accept -> lwip_accept ->
accept_task -> vPortTaskWrapper`. That is a real call graph of the whole
system with nothing added to the build.

Two things about it, both measured:

- **The blocked-task leaf is an artifact.** A halted blocked task saves a PC in
  `vPortClearInterruptMaskFromISR`, so every blocked task shows that frame; it
  says nothing about what the task is doing. The sampler keeps the running
  task(s) only, rather than let the artifact swamp the histogram.
- **Halting starves anything socket- or radio-driven.** The network stack runs
  on the halted core, so a client cannot send the request that would make the
  server work. Sampling the VNC path while a viewer drags is therefore
  self-defeating in the same way the BT audio case below is: the sample stops
  the thing being measured. It catches `update_send` when a request is already
  queued, but the busy fraction it reports is an underestimate. A target left
  halted is worse than useless -- it answers no SSH, no ping and no VNC until
  something resumes it (`monitor resume`).

### 3. SystemView: the timeline

Task switches, ISR entry and CPU load on a timeline, streaming without halting --
so it can watch the VNC or audio path *while it runs*. It is a separate build:

    make PROFILE=sysview build
    make PROFILE=sysview flash-ota

`profiles/sysview.conf` becomes `sdkconfig.<target>-sysview` in
`build-<target>-sysview`; a release is the normal build and links none of it
(the release image is byte-identical with the component declared). The encoder is
`espressif/esp_sysview`; `main/trace.c` overrides
`esp_trace_get_user_params()` to name it "sysview" -- Kconfig's external-library
default is the generic "ext" -- and to select the CPU. Without that override the
image aborts at boot in `ipc0` with `init function ... has failed (0x105)`.

**Transport: USB-Serial/JTAG, one CPU.** `esp_trace` has two transports and on
S31 only one works:

| | apptrace over JTAG (`esp sysview` / `_mcore`) | USB-Serial/JTAG |
|---|---|---|
| host | OpenOCD + GDB | SEGGER SystemView directly |
| cores | multi-core, one file | one CPU, filtered |
| S31 | **broken** | works |

OpenOCD 20260703 and 20260831 both fail before touching the firmware --
`Failed to get max trace block size!` / `Failed to init cmd ctx (-4)!` --
because the apptrace control block comes from the target's semihosting parameter
(`esp_riscv.c:842`) and never resolves for S31. No `CONFIG_` reaches it and no
upstream issue covers it; `tools/sysview.py` automates the JTAG route for when
that changes. Until then the profile traces **one CPU**:
`CONFIG_ESPIX_TRACE_CORE` is 0 or 1, and since espix pins `espix:vnc` to core 1,
the display path is 1.

**Recording.** In SystemView: Target -> Start Recording, Target Interface
**UART**, COM port `/dev/cu.usbmodem101` (the USB-DBG port -- not
`/dev/cu.usbserial-*`, which is the shell console), any baud: the CDC ignores
it. Use **SEGGER's stock** `SYSVIEW_FreeRTOS.txt`; the component emits SEGGER's
event IDs, while the IDF file under `tools/esp_app_trace/` is the legacy
apptrace mapping and mis-names every event. `Export Data -> CSV` is what the
analyzer reads; saving the `.SVDat` is not needed.

**Reading it.** `tools/sysview-csv.py <export.csv>` reduces the RFB markers to a
per-update table -- canvas, encode CPU (encode minus wire), wire, the copy vs
pixels path, and bytes and flushes per packet. The markers come from `rfb.c` in
this build only: 0 canvas, 1 encode, 2 wire, 3 copy, 4 pixels.

**Worked example: the drag.** The tool first reported that 69% of drag updates
sent no copy, which looked like the bug. It was not: cross-tabbing `moves`
against bytes showed the *copy* updates were the expensive ones, ~190 KB each,
because CopyRect moved only the overlap of the old and new window and the newly
exposed side went as pixels. Copying the whole window clipped to the canvas
instead took the drag from **9.4 MB to 2.05 MB**, the wire from **67% to 34%** of
update time, and removed the encode tail. Two changes: `espix_canvas_moved()`
now merges consecutive motions of one rectangle (the note that says what moved),
and `espix_window_move()` copies the clipped window rather than just its
overlap. See docs/DISPLAY.md.

**Worked example: the send buffer.** The same table answers "did that lwIP
change help?" without guessing. Two drags recorded on the same path, one at
`TCP_SND_BUF` 32768 and one at 114688, binned by bytes per update:

| bytes/update | 32K wire | 114688 wire |
|---|---|---|
| < 4 KB | 3.3 MB/s | 3.1 MB/s |
| 4-16 KB | 9.4 MB/s | 9.7 MB/s |
| 16-64 KB | 7.7 MB/s | 11.4 MB/s |
| > 64 KB | 6.5 MB/s | 10.1 MB/s |

Small updates do not move: that wire time is the per-write cost, not the
buffer. The large ones gain ~50%, and the worst update stayed ~16 ms even
though the largest grew from 101 KB to 155 KB. Binning is what makes the two
drags comparable -- the raw mean bytes/update differed by 50% between them.

**Volume.** A busy trace is ~3.5k events/s, most of it the SEGGER port's own
`xTaskGetTickCountFromISR` and `vTaskSetApplicationTaskTag` bookkeeping. The USJ
ring is raised to 32 KB in `profiles/sysview.conf`; the 2 KB default overflows
on the first busy second.

### What halting cannot sample: live Bluetooth audio

The GDB stack sampler **halts the cores** to read them. OpenOCD's `init` halts
them too, which is why simply leaving OpenOCD running freezes the console. For
a live A2DP stream that is fatal: each sample stops the CPU for the round trip,
the link starves, and the sink drops.
So these tools cannot profile the audio path *while it is playing* -- the
measurement prevents the thing being measured.

The honest split:

- **Realtime / BT audio timing** -> **SystemView** (section 3). It streams
events without halting, so the target keeps running. That is the tool for "is
the audio task getting scheduled", not the sampler.
- **Anything not tied to the link** -- boot, filesystem, a decode loop, a
  benchmark command -- the halt sampler is ideal and instrumentation-free.
- **Narrow questions** -> the timing already in the build (read/decode/feed ms)
or `esp_cpu_get_cycle_count()` around one region.

### 4. Core dump and live GDB

`tools/coredump.sh` already decodes panic dumps. With JTAG the same GDB attaches
to a live target instead, so a fault can be inspected where it happened rather
than reconstructed from a written image.

## What to reach for

- **"What is eating the CPU"** -> `top`. Built, no JTAG, no reflash.
- **"What is the display path costing"** -> the counters already in the build.
  `log vnc info` turns on `send: 100 updates, mean N us (canvas, encode,
  wire), worst M, mean R rects`; `log display info` turns on the input-queue
  line. This is permanent instrumentation, not something rebuilt per question,
  and it survives halting because nothing is sampled.
- **"Show me the call graph"** -> `tools/jtag-profile.py`. Verified working.
  It halts, so it suits boot, filesystems, decode loops and anything not driven
  by the network or the radio.
- **"Show me the schedule"** -> `make PROFILE=sysview flash-ota`, then SystemView
  over USB-Serial/JTAG (section 3). Not free -- a separate build and reflash --
  but it is the only live, non-halting view, and the JTAG route that would give
  both cores at once is broken on S31.
- `heap_trace` behind a config option, for allocation questions.
