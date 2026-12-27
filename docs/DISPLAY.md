# The display service

espix has no screen of its own. The screen is a canvas in PSRAM and a VNC
client on a laptop is the monitor, which needs no display hardware and is a
better development loop than a small panel. The chip's display hardware --
PPA (fill, blit, scale, rotate, blend, colour convert), the JPEG codec, the
2D-DMA -- is used and measured through it.

VNC is the family name; the protocol every client speaks is **RFB**
([RFC 6143](https://www.rfc-editor.org/rfc/rfc6143.html)). espix implements
RFB rather than porting a server: TigerVNC's server is `Xvnc`, an X server with
an RFB backend, and porting it means porting X. The clients are the
conformance test.

## Contents

- [Using it](#using-it)
  - [Resizing, live](#resizing-live)
  - [A full-screen app's own mode](#a-full-screen-apps-own-mode)
  - [Passwords, and a network you do not control](#passwords-and-a-network-you-do-not-control)
- [How it works](#how-it-works)
  - [The canvas, input and the owner](#the-canvas-input-and-the-owner)
  - [The encoder](#the-encoder)
- [The on-screen console](#the-on-screen-console)
- [The desktop](#the-desktop)
  - [Surfaces and the compositor](#surfaces-and-the-compositor)
  - [An app's window](#an-apps-window)
  - [Input, apps and launchers](#input-apps-and-launchers)
  - [The terminal](#the-terminal)
  - [Drawing a window, measured](#drawing-a-window-measured)
- [VNC encodings and clients](#vnc-encodings-and-clients)
- [What it costs](#what-it-costs)
- [Video](#video)
- [Known limitations](#known-limitations)
- [Not done](#not-done)

## Using it

```
espix> vnc start              # 800x600 canvas, listening on 5900
espix> vnc status             # port, clients, authentication, the address to use
espix> vnc password <pw>      # replace the default password
espix> vnc nopassword         # no authentication for the rest of the boot
espix> vnc stop               # stop the listener and free the canvas

espix> display start          # the canvas alone: what a panel or local input uses
espix> display size 1024x768  # live resize; the viewer resizes, it does not reconnect
espix> display bench [jpeg]   # the primitives, software against the accelerators

espix> desktop start          # the desktop; stop and status as expected
espix> desktop open files     # an app by name, or a file by its path
espix> desktop ls             # every window, button, menu row and icon, and where
espix> desktop bench          # each window drawn whole, in each way there is
espix> desktop redraw [comp]  # everything drawn and composited afresh ('comp': composited only)
```

Point any VNC client at `espix:5900`. Nothing is allocated at boot: `vnc start`
or `display start` creates the canvas and stopping gives it all back. A client
attaching when nothing owns the screen gets the
[on-screen console](#the-on-screen-console); `desktop start` asks for the
desktop instead.

### Resizing, live

`display size <w>x<h>` reallocates the canvas in place and tells the viewer, so
it resizes on the same connection. The desktop re-clamps its windows into the
new bounds; window surfaces are per-window and survive. The size is kept in
`/etc/display.conf` across reboots; the desktop's Settings app changes it too.

The viewer is told with whichever pseudo-encoding it offered:
ExtendedDesktopSize (-308, TigerVNC) or DesktopSize (-223, RealVNC). A client
that offered neither is dropped and reconnects at the new size. Each client's
offered encodings are logged.

### A full-screen app's own mode

`espix_gfx_open_mode(w, h)` asks for a canvas size while the app owns the
screen. It is applied at the claim, put back at the release, and never written
to `/etc/display.conf`. `0, 0` leaves the canvas as it is.

    desktop at 800x600  ->  Doom opens at 320x240  ->  800x600 again on exit

Doom asks for 320x240, not the 320x200 it renders: its pixels are not square,
and the present stretches 320x200 onto 4:3. RFB has no "scale this
framebuffer" message, so the viewer decides what a small canvas looks like:
RealVNC scales it to the window, TigerVNC on macOS does not scale.

The S31's PPA scales by sixteenths and leaves the rest of the target untouched, so
espix makes a size in between out of runs at the two steps around it
(`ppa_scale_runs()`): 200 rows become 240 as 64 at 19/16, 48 at 20/16 and 88 at
19/16. It costs about 1 ms a frame where one direction needs it, 4 ms for both.

`espix_gfx_open_mode()` is a separate entry point rather than two more
arguments on `espix_gfx_open()`, so an app built before it does not hand the
display two garbage registers.

### Passwords, and a network you do not control

The default password is `espix`, and it is public on purpose: macOS Screen
Sharing will not connect without one.
- RFB 3.3 (Screen Sharing) has the server dictate the type, so it gets VNC
  authentication.
- RFB 3.7+ offers None first and VNC authentication second, so TigerVNC and
  RealVNC connect without a password.

The password is a compatibility mechanism, not a security boundary: a client
that can choose picks None. `vnc password <pw>` stores only the eight-byte DES
key (`/etc/vnc.key`, 0600), which is a password equivalent, as RFB type 2
requires.

On a network you do not control, tunnel it:

    ssh -N -L 5900:127.0.0.1:5900 esp@<board>

then connect to `localhost:5900`. This covers every client, including Screen
Sharing, which has no VeNCrypt. The `-N` matters: espix's sshd carries one
channel per connection, so a forward and a shell cannot share one.

## How it works

```
  input sources                  the screen                backends
  -------------                  ----------                --------
  RFB connection  --+
                    +--> espix_display_input() --> owner->input()
  USB HID         --+                                    |
                                                         v
                            canvas (RGB565, PSRAM) + damage list ---+--> RFB
                                                                     +--> panel (later)
```

### The canvas, input and the owner

- **The canvas** (`display.c`) is an RGB565 surface in PSRAM with a damage
  list. RGB565 is what the PPA, the JPEG encoder and an RGB panel want. 800x600
  is 960 KiB.
- **Input is a call, not a queue.** `espix_display_input()` serves every source
  and calls the owner's `input()` in the poster's context: the RFB task for a
  viewer, the HID task for a local keyboard or mouse. `espix_usb` turns HID
  reports into the X11 keysyms a viewer sends, so owners cannot tell the two
  apart. The service owns the pointer position, because a viewer says where it
  is and a mouse says how far it moved.
- **The screen has one owner.** `espix_display_claim()`, `release()` and
  `owner()` name whose model is rendered. Each owner keeps its own state and a
  switch is a repaint, so the console keeps running behind a desktop. A new
  owner takes over rather than being refused. `claim()` pushes the owner it
  displaced and `release()` restores it; a screen released while displaced is
  dropped from that stack.
- **An app that dies holding the canvas lock** orphans it rather than
  force-releasing it, because a FreeRTOS mutex walks its holder's TCB on the
  next give. The desktop resets its pointer state when it gets the screen back,
  since the launching click's release went to the app.
- **The backend** (`rfb.c`) is a client of the canvas, so a second backend (a
  panel) can be added without the owners knowing. It runs on core 1, away from
  the network stack.

### The encoder

- **It reads the canvas itself.** It takes the damage under the canvas lock and
  encodes without it, so drawing goes on. Each tile is taken whole before it is
  encoded. A copy whose source overlaps what is being read goes as pixels at
  the destination (`read_carry()`), and a resize keeps the pixels being read
  until it ends (`espix_canvas_read_begin`).
- **What wakes it.** A viewer keeps one `FramebufferUpdateRequest` outstanding,
  and the server holds it rather than answering empty. While one is owed, a
  change to the canvas wakes the loop through an eventfd.
- **A viewer's buffers outlive it.** A row, a ZRLE tile and a 64 KB output
  buffer stay allocated for the next viewer, and go with `vnc stop` or a canvas
  resize, so a reconnect works on an S3 whose PSRAM an app has fragmented.
- **An app learns when its frame was taken.** The canvas counts changes
  (`espix_canvas_seq()`) and the encoder marks how far it has sent. A present
  records the count it made, and the app gets `ESPIX_INPUT_FRAME` once the
  encoder is past it: at once with no viewer, and not while its window is
  hidden. The LVGL driver paces itself on it with `LV_ESPIX_PACE=1`.
- **The pointer is never in the canvas.** The canvas holds a sprite and a
  position (`espix_canvas_cursor_shape`, `_at`). A viewer that offers the Cursor
  pseudo-encoding (-239) gets the shape when it changes and draws the pointer
  itself, and PointerPos (-232) tells it where a local mouse put it. For any
  other viewer the encoder draws the sprite into each tile. A new owner starts
  with the pointer hidden. There are five shapes: the arrow and four resize
  arrows.

## The on-screen console

`components/espix_shell/canvas_console.c` is the shell's third transport, after
UART and SSH: the same commands, history and line editor, drawn into the
canvas. It claims the screen when a viewer attaches and nothing else owns it.
It runs as `esp`, not root. A headless board allocates none of it.

- **The terminal is libvterm**, set up by `espix_vt` (`vt.c`) as the desktop's
  terminal is: scroll regions, the alternate screen, insert and delete line,
  UTF-8, 256 and 24-bit colour, the Tango palette. It draws without LVGL, so it
  works without the desktop.
- **Terminus 8x16**, regular and bold, as 1-bit bitmaps (`font_console.c`,
  generated by `tools/gen-console-font.py`): 13 KB. Box drawing and block
  elements are drawn as shapes (`espix_vt_draw_shape`) so lines join.
- **A full-screen scroll is a copy**: the canvas moves the rows and the viewer
  gets a CopyRect.
- **The cursor is drawn after the write**, not at libvterm's cursor callback,
  which fires while the scrolls it implies are still pending.
- **The grid follows the canvas** (98x37 at 800x600). It costs about 145 KB of
  PSRAM at 800x600 while a viewer is attached.
- **Keys go through libvterm**, so an app in keypad mode gets `ESC O A`.
  Control characters are made from modifiers, because an RFB `KeyEvent` has no
  modifier field.

Starting the line editor here has three preconditions:
- **`espix_term` answers the editor's `ESC[5n` probe.** On a framebuffer espix
  is the terminal and nothing else would answer. Without `ESC[0n` in 500 ms,
  `esp_linenoise` decides the terminal is dumb and turns editing off.
- **The tty and its lock exist before `esp_linenoise_create_instance()`**,
  because the instance sends its query at creation.
- **Never call `esp_linenoise_probe()`**: it `fcntl()`s a descriptor that is
  only a key here.

The terminal is a tty (`components/espix_tty`) like the serial console's: its
line discipline does ICRNL, echo and the signal keys. Ctrl-C at the prompt is
the editor's `EAGAIN` (abandon the line), not end of input.

## The desktop

`components/espix_desktop` is a screen owner like the console. A full-screen
app that claims the screen does not stop it: the desktop keeps its windows and
is restored when the app releases the screen. LVGL 9.6
(`components/espix_lvgl`) draws inside each surface; espix's compositor does
everything between surfaces. Both are build options, `CONFIG_ESPIX_DESKTOP` and
`CONFIG_ESPIX_LVGL`, on by default; linked, the desktop costs about 290 KB of
PSRAM whether it runs or not.

```
 apps: terminal, files, photo, music, video, settings, about       apps/
        | LVGL objects in a window's content area
 shell: windows and chrome, taskbar, start menu, icons, dialogs    window.c input.c shell/
        | one lv_display per surface, DIRECT into its pixels; a flush is damage
 compositor: z-order, damage, repair, copies, overlays, cursor     compositor.c
        | PPA blits on the S31, software on the S3
 espix_display: canvas, owner, RFB, image and JPEG, the PPA arbiter
```

### Surfaces and the compositor

- **Every surface is an LVGL display.** A window, the taskbar, the start menu
  and the icon column each own an RGB565 surface in PSRAM and an `lv_display` in
  DIRECT mode drawing into it. LVGL redraws only what was invalidated, and its
  flush becomes compositor damage. A layer is shown after its first complete
  flush. Title bars and buttons are LVGL objects in the window's own surface.
- **A move is a copy, never a redraw.** Moving, raising or restacking a layer
  blits from surfaces that already hold their content, and the viewer gets a
  CopyRect. Where no layer covers the screen it is a fill: the background is a
  colour.
- **Each damaged pixel is written once.** Layers are opaque, so the compositor
  works top down and gives each layer only what no layer above covers. On the
  S3, dragging a window across three others costs 4.5-5.5 ms a frame.
- **Overlays draw what LVGL does not**: a video frame or photo is composited
  from its own buffer, and if it came from a JPEG the backend sends that JPEG.
- **A window drag** sends a CopyRect plus the strips it uncovers
  (`flush_moved()` in `compositor.c`). For a viewer that draws the pointer
  itself, the window's body is not composited until the drop: the canvas holds
  it as a hole (`espix_canvas_set_hole()`). Motions inside a 16 ms tick are
  owed, not applied. On the S31 a 602x468 window costs about 3,800 pixels an
  update and keeps up with 60 composites a second; 61-desktop holds a motion's
  median under 4 KB.
- **One task calls LVGL.** `espix:desktop` owns every LVGL object; other tasks
  post to its queue (`espix_desktop_post()`). Each turn drains the queue, runs
  LVGL's timers and composites. Pointer moves are coalesced. LVGL runs on
  FreeRTOS for its two drawing threads; `desktop stop` deinitialises LVGL and
  frees their stacks.
- **Fonts and icons are generated**: Inter for the interface, DejaVu Sans Mono
  for the terminal, Lucide for icons, at 4 bpp by `tools/gen-fonts.sh`, and
  committed under `components/espix_lvgl/fonts/` so a build needs no Node.
  Colours, metrics and styles are in `theme.c`.

### An app's window

`espix_gfx_open_window()` (`appwin.c`, over `espix_gfx_wm.h`) asks the desktop
for a window with a content size. Without a desktop on screen, the same call
takes the screen.

- **The content is an overlay**, drawn from a buffer the kernel holds for the
  app: on the S3 the app draws into it, on the S31 present copies the app's
  surface in. The window's own surface is only its title bar; the compositor
  fills the border.
- **Or the app attaches its own surface** (`espix_gfx_attach()`), as a Wayland
  client does: the desktop composites the app's surface directly, with no copy
  and no window buffer, and keeps showing it after the app frees it. On return
  the previously attached surface is the app's to draw again. A resize asks
  the app to attach one at the new size.
- **A present only wakes the desktop**, so the app never waits on the desktop
  lock. While the app draws into the window's buffer, the desktop fills that
  part with the window colour until the next present.
- **Input**: the content sends the pointer and keys to the app's queue, with
  LEAVE when the pointer goes and FOCUS when the keyboard comes or goes.
- **Resize**: the app gets a new buffer with the old pixels in its corner and
  an `ESPIX_INPUT_RESIZE`. With no memory for the buffer the window keeps its
  size.

### Input, apps and launchers

- **Input goes to the layer under the pointer**, and a press stays with that
  layer until the release. A title bar drags; a double press maximises. Edges
  and corners resize: the zone is 4 pixels outside the border and 3 inside, 14
  along each edge at a corner. The new bounds show as an outline and the
  release resizes once. `desk_win_set_fixed()` removes the zones and maximise.
- **Keys go to the focused window**: its own handler first (terminal, video),
  then LVGL's keypad and focus group. The wheel scrolls what is under the
  pointer; a press within 12 pixels of a scrollable object's right edge drags
  its scrollbar.
- **Built-in apps are a table** (`apps/registry.c`): name, label, icon, whether
  the start menu lists it, and the extensions it opens. `desktop open <path>`
  and a double click in Files open a file with whatever claims its extension.
- **Programs on the filesystem come from desktop entries** (`launchers.c`, see
  apps/README). The start menu's Applications lists
  `/usr/share/applications` and `~/.local/share/applications`, reread when
  either changed. The icon column shows `~/Desktop`'s entries, then volumes
  mounted under `/mnt` or `/media`; it checks every 5 s, but only rescans after
  a write (`espix_fs_changes()`).
- **`desktop ls`** prints windows, taskbar buttons, open menu rows and icons
  with their positions. Tests click from it rather than from fixed coordinates.

### The terminal

The desktop's terminal is libvterm 0.3.3 (`components/libvterm`) drawing into
an LVGL widget. `espix_term` runs the session (tty, line editor, shell) and
hands its output to the window. That is what lets htop and nano draw as they
do over SSH.

- Text in runs of one style, anti-aliased; box drawing and block elements as
  rectangles on cell boundaries.
- 256 colours through an RGB565 table, Tango for the first sixteen; a block
  cursor, outlined while unfocused.
- Scrollback by wheel, scrollbar or Shift+PgUp/PgDn: 1000 lines with 8 MB of
  PSRAM or more, 300 below.
- Lines rewrap when the width changes (libvterm's reflow).
- Output is drained once a frame (14 ms) in chunks of up to 2 KiB. A
  full-screen scroll moves the surface's rows and goes out as a CopyRect; the
  canvas carries unsent damage along with the move (`damage_carry()`).
  63-desktop-term checks the viewer's picture against a full frame and a fresh
  redraw.
- `exit` closes the window: a window runs one session (`espix_term_once()`).

### Drawing a window, measured

`desktop bench`, 800x600, two drawing threads, LVGL at `-O2`, fastest of five:

| window | S31 | + PPA fills | partial | S3 | partial |
|---|---|---|---|---|---|
| Terminal 654x444 | 23.9 ms | **22.7** | 76.3 | **50.0** | 82.3 |
| Settings 602x468 | 15.9 | **13.9** | 67.8 | **35.1** | 78.2 |
| Files 642x468 | 18.9 | **17.0** | 103.8 | **37.8** | 90.6 |
| About 322x178 | 3.1 | **3.1** | 9.3 | **6.8** | 10.3 |

- **LVGL is built at `-O2`**, the rest of the firmware at `-Os`: 4-13% off
  a window on the S31, 1-3% on the S3, for 12 KB of code.
- **The PPA takes large fills on the S31** (`draw_ppa.c`): opaque,
  square-cornered fills in a display's own surface, through espix's arbitrated
  fill. Beside the drawing threads it only takes fills of 64k pixels or more,
  since its cache maintenance covers whole rows: 6-12%. LVGL's stock PPA unit
  is not used: it waits for ever and bypasses the arbiter.
- **Two drawing threads** take 28-33% off on the S31 and 10-22% on the S3, for
  two 6 KiB internal stacks.
- **Partial rendering loses on both**: re-walking the widget tree per band
  costs more than drawing into PSRAM. Every display draws into its surface.
- **The S3's PIE SIMD does not pay**: esp_lvgl_port's PIE routines were up to
  24% slower, as a task's first PIE instruction pins it to a core and both
  drawing threads landed on one.

## VNC encodings and clients

An 800x600 frame raw at 32bpp is 1.9 MiB, so encoding decides usability.

| Encoding | Used when | Notes |
|---|---|---|
| Raw (0) | the fallback | |
| CopyRect (1) | a move, a scroll | 16 bytes |
| Hextile (5) | the client offers it, whatever its order | subrects for flat tiles with an edge or text |
| ZRLE (16) | the client offers it without Hextile | 12-15 KB a full desktop against Hextile's 58-69, but 119 ms against 66 on the S3 (87 against 50 on the S31); pays below ~10 Mbit/s |
| Tight JPEG (7) | the client allows a lossy quality level | photographic rectangles, by colours and edges; hardware encode only; a JPEG overlay goes as its own bytes |

A screen owner that draws its own interface sets `lossless` in
`espix_screen_t` and the JPEG classifier is skipped, since anti-aliased text
classifies as photographic. ZRLE deflates with the ROM's miniz, one stream per
connection.

The pixel conversion (`row_to_pf()`) copies RGB565 straight through when the
client accepts it, and has a fast path for 32bpp rgb888. Colour-map clients are
refused.

Clients:
- **TigerVNC** speaks 3.8, security None, and asks for 32bpp. On a Retina Mac it
  draws one device pixel per framebuffer pixel, so the desktop fills the
  bottom-left quarter of its window; the server cannot fix that. "client asks
  for WxH" in the log shows what it believes.
- **macOS Screen Sharing** speaks 3.3, requires a password, and after a
  successful VNC-auth exchange wants the SecurityResult (unlike the None case);
  without it, it waits ten seconds and fails. It is Retina-aware, the better
  client on a Mac.
- **RealVNC** offers DesktopSize, not ExtendedDesktopSize, and scales to its
  window.

## What it costs

`display bench` times fill and blit at five sizes, software against the
accelerator, each on the board in its column. Mpx/s, higher is better:

| | 32x32 | 64x64 | 128x128 | 256x256 | 800x600 |
|---|---|---|---|---|---|
| **S31 fill, software** | 59.9 | 62.0 | 62.5 | 37.8 | 37.8 |
| **S31 fill, PPA FILL** | 14.9 | 42.8 | 76.5 | 96.0 | **105.1** |
| **S3 fill, software** | 98 | 108 | 106 | 17.5 | 17.3 |
| **S31 blit, software** | 25.3 | 25.9 | 26.1 | 17.2 | 17.2 |
| **S31 blit, PPA SRM** | 7.9 | 20.0 | 37.1 | 47.6 | **49.2** |
| **S3 blit, software** | 18.3 | 20.8 | 10.5 | 10.4 | 10.4 |

Composite operations, in milliseconds:

| | size | S31 software | S31 accelerated | | S3 software |
|---|---|---|---|---|---|
| **repaint** -- background, then both windows | 800x600 | 19.1 ms | **7.1 ms** | 2.7x | 37.8 ms |
| **window** -- frame, title, 20x56 font8x8 text | 456x186 | 7.3 ms | **6.3 ms** | 1.2x | 12.3 ms |
| **jpeg decode** -- test.jpg, 23 KB | 480x330 | 116.7 ms | **12.4 ms** | 9.4x | 123 ms |

And the encoder's conversion, RGB565 to ARGB8888, on the S31:

| | 32x32 | 128x128 | 456x186 | 800x600 |
|---|---|---|---|---|
| **software** | 12.2 | 8.5 | 8.5 | 8.5 |
| **PPA SRM** | 9.2 | 35.9 | 39.0 | **42.1** |

- **The PPA has a fixed cost per transaction** (about 57 µs: descriptors, DMA
  start, completion), so it loses below about 64x64 and wins 3-5x above.
  `ESPIX_DISPLAY_ACCEL_MIN_PX` (2048) is the threshold; most of what a desktop
  draws (a cursor, a cell, an icon) sits around it.
- **The software loop is memory-bound**: a blit runs at about half a fill's
  rate. The PPA brings a better route to memory, not fewer instructions.
- **Every accelerated number is verified against the pixels first.** PPA FILL's
  `fill_color_val` takes 0x00RRGGBB whatever the colour mode, which the check
  caught on the first run.
- **The JPEG row is checked as a count**: the share of pixels within 16/255 of
  the software decoder's, 98%. The two decoders round differently; a wrong
  pitch or byte order drops it to near zero.
- **PPA conversion is not bit-exact**: it expands 565 as `v << 3` where software
  replicates the top bits, up to 7/255 off. It is not wired into the encoder.
- **The S3 has no PPA, 2D-DMA or JPEG codec**, so its software path is the
  implementation, kept on every target. A full redraw runs at about 26 fps on
  the S3 against 140 on the S31.
- **A drag cannot be timed from a VNC client**: the number is the network, not
  the repaint. The figures above are the honest ones.

**The encoder, on a game.** The server logs its own split every hundred
updates. Doom at a 320x240 canvas, one viewer: encode 26 ms an update (17.4 ms
of it the run-and-subrect analysis, 5.9 ms emitting), wire 11.9 ms, 41 ms an
update server side. `rfb.c` and `display.c` are built at `-O2`. Forcing Raw
cuts encode to 20.5 ms but nearly doubles the bytes and lowers the frame rate.
Doom itself runs `-timedemo demo1` at 36-44 fps with no viewer.

## Video

The video player reads MJPEG, raw or in an AVI with PCM audio. The S31 and P4
decode each frame in the JPEG codec (640x480 in 5-6 ms, 24 fps held); the S3
uses TJpgDec. A viewer that accepts JPEG gets each frame's own JPEG.

H.264 is not supported. Measured facts for when it is reconsidered:
- `espressif/esp_h264`'s software decoder (tinyH264's h264bsd, with an S31
  assembly path) accepts **Baseline only** (`profile_idc == 66`): no CABAC, no
  B-slices. A default x264 encode is High profile and does not decode.
- On the S31 it decodes 640x480 at 15.4 fps (16.9 dual-task) and 1280x720 at
  5.6 (6.4): an order of magnitude behind the JPEG codec.
- The conversion would be free: PPA SRM takes YUV420 input
  (`PPA_SRM_COLOR_MODE_YUV420`) and returns RGB565 scaled to the canvas, as long
  as sizes and offsets are even, which macroblock-aligned frames are.

## Known limitations

- **One client at a time**, like `sshd`.
- **Authentication is weak and not enforced** against a client that can choose:
  RFB type 2 is one DES challenge (hand-written in `vnc_des.c`, since mbedtls
  4.1 has no DES) and protects nothing after the handshake. RFB is unencrypted;
  tunnel it over SSH off the LAN.
- **The VNC password is separate from the account's.** Type 2 has no username
  and needs a key, not a hash.
- **A killed app that died holding the canvas** leaves the canvas lock orphaned
  for the rest of the boot (KNOWN-ISSUES).
- **Files opens text (nano in a terminal), JPEG (Photo), MP3/WAV/AAC/FLAC
  (Music) and MJPEG/AVI (Video), nothing else.** Directory sizes fill in from
  their own task. Neither Files nor the desktop mounts anything.
- **A JPEG has to be baseline**; a progressive one shows "no image" and the
  reason is logged. The fallback decoder is TJpgDec in ROM. macOS `sips` keeps a
  progressive source progressive; a round trip through PNG gives baseline.
- **The on-screen console has no scrollback**, each viewer gets a fresh
  console and session, and its 1-bit font is not anti-aliased.
- **RFB 3.3 or 3.7+**; 3.4-3.6 had no viewers.

## Not done

- **Alpha through PPA BLEND**: nothing has needed it.
- **PPA conversion and scaling in the encoder**: measured above, not wired in.
  It would need a copy of the canvas in the client's format and a 32-bit
  Hextile path; the conversion only dominates a full frame or a photograph.
- **Skipping unchanged bands**: keep the last-sent canvas per connection and
  drop byte-identical rows from the damage. Little for a game that presents
  every frame (about 16% of Doom's rows are static), more for the desktop.
- **A rect-aware scaled present**: `espix_canvas_scale_surface()` damages the
  whole canvas.
- **Encoding on both cores**: the analysis is not bandwidth-bound, so two
  halves of the tile grid could overlap.
- **2D-DMA for moves**: PPA SRM does them.
