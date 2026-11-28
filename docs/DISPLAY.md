# The display service, and why it comes before a screen

espix has no display, and the interesting hardware on this chip is all display
hardware: PPA (fill, blit, scale, rotate, mirror, blend, colour convert), the
JPEG codec (decode *and* encode), the 2D-DMA engine, and LCD_CAM for a real
panel. None of it can be judged without something to look at, and a physical
panel is a poor development loop anyway -- small, fixed, and on the wrong side
of the desk.

The way out is not to wait for a screen. It is to notice that a remote
framebuffer needs no display hardware at all: the "screen" is a buffer in
PSRAM, and a VNC client on a laptop is the monitor. That is a better loop than
a 4-inch panel, and it is what this component is.

## What VNC actually is

VNC is a family name, not a protocol. Every VNC client -- TigerVNC, RealVNC,
macOS Screen Sharing, noVNC in a browser -- speaks **RFB**, the Remote
Framebuffer protocol, standardised as [RFC 6143](https://www.rfc-editor.org/rfc/rfc6143.html).
That is the contract worth checking against, and it is a wire format rather
than a codebase, which is why the interoperability comes free.

### Why not port TigerVNC

The tempting move is to compile TigerVNC with the IDF toolchain and run it as
an espix app. It is the wrong layer. TigerVNC's server is `Xvnc`, which is not
a VNC server that happens to have a display -- it **is** an X server, an
Xorg-derived one, with an RFB backend attached. "Compiling it" means porting
X11 server internals, `pixman`, `libXfont2`, `freetype`/`fontconfig`, `fork`
and `exec`, shared memory, and a process model built for an MMU-based OS. The
size of the tarball is not the problem; the shape of the dependency graph is.
And having ported it you would have a grey screen and no window manager.

There is a legitimate version of that instinct: porting something real is how
you discover which POSIX surface espix is missing. But the same lesson comes
from porting **libvncserver** (small C, `rfbNewFramebuffer()` and callbacks),
which is two orders of magnitude less work and leaves a working server behind.
Neither is needed for the first milestone; both are a later, optional spike.

## Architecture

```
  input sources                  the screen                backends
  -------------                  ----------                --------
  RFB connection  --+
                    +--> espix_display_input() --> owner->input()
  USB HID         --+                                    |
                                                         v
                            canvas (RGB565, PSRAM) + damage list ---+--> RFB
                                                                     +--> panel
```

Three pieces, and the seams between them are the point:

- **The canvas** (`display.c`) is an RGB565 surface in PSRAM plus a damage
  list. RGB565 because that is what the hardware path wants -- PPA converts and
  scales it, the JPEG encoder eats it, an RGB panel matches it.
- **Input is a call, not a queue.** One entry point, `espix_display_input()`,
  serves every source and dispatches straight into the current owner's
  `input()` in the poster's context -- the RFB task for a viewer, the HID task
  for a local keyboard or mouse, which is what that second input source turned
  out to be: `espix_usb` decodes boot-protocol HID reports into the same X11
  keysyms a viewer sends, so the console and the desktop cannot tell them apart,
  and neither of them had to change. The service keeps no queue and no task of
  its own: an owner that needs a thread keeps one, as the desktop does, because
  LVGL runs on one task and the RFB task must not wait on a redraw. The pointer
  position belongs to the service, because two sources feed it -- a viewer says
  *where* it is, a local mouse says *how far* it moved.
- **The screen has exactly one owner.** `espix_display_claim()` / `release()` /
  `owner()` name whose model is rendered, not who owns the canvas: each side
  keeps its own state and a switch is a repaint, which is what lets the console
  keep running invisibly behind a desktop. A new owner takes over rather than
  being refused, because the console is where you would start a desktop from --
  the one place refusing could not work.
- **The backend** (`rfb.c`) serves the canvas over TCP. It is a client of the
  canvas, not part of it, which is what lets a second backend (an RGB panel, an
  SPI display) be added without either owner knowing.
- **The encoder reads the canvas itself.** It takes the damage under the
  canvas lock and encodes from the canvas without it: drawing goes on, and what
  it changes under the encoder is damage the next update sends. A move while it
  reads is noted as damage, since a client's copy would move pixels it was sent
  from after it, and a resize keeps the pixels being read until it ends
  (`espix_canvas_read_begin`). Each tile is taken whole before it is encoded,
  so an encoder that reads a pixel twice sees one value. On the S3, sending an
  800x600 desktop whole: 84 ms an update against 101 with the copy this
  replaced (31 ms of it copying), and 930 KB less PSRAM while a viewer is on.
- **A viewer's buffers outlive it:** a row, a ZRLE tile and a 64 KB output
  buffer stay allocated for the next viewer, and go with `vnc stop` or a change
  of canvas size, so a viewer that dropped finds them on an S3 whose PSRAM an
  app has broken up.
- **What drives an update, and why a local mouse used to feel slow.** A viewer
  keeps one `FramebufferUpdateRequest` outstanding, and the server holds it
  rather than answering with an empty update -- so the only thing that decides
  how long a change made by *another task* waits is the loop's receive timeout.
  It is 10 ms while an update is owed and 250 ms while none is, because there is
  nothing to send until the client asks. That is the entire difference between a
  local pointer and a remote one: a remote move is sent the instant the client's
  own message is handled, while a local one has nothing to wake the loop but that
  timeout. At 250 ms it was measurable -- 5-12 updates a second, against 40-108
  after.

## The on-screen console

`components/espix_shell/canvas_console.c` is the third transport for the same
shell, after the UART console and the SSH channel: the same command registry,
the same history, the same line editor, drawn into the canvas instead of a
terminal. It is a screen owner like any other program -- it claims the screen
when a viewer attaches and nothing else owns it, which is why a board with a
VNC client and no desktop still gives you a shell. It runs as `esp`, not root:
the serial console is root because holding the board has already won, and a
viewer over the network has not. A headless board allocates none of it.

The terminal is libvterm, as the desktop's window is -- one emulator for both,
set up the same way by `espix_vt` (`components/espix_shell/vt.c`): xterm's
scroll regions, the alternate screen, insert and delete line, UTF-8, 256 and
24-bit colour, the Tango palette. It is drawn without LVGL, so it works in a
build without the desktop:

- **Terminus 8x16**, regular and bold, as plain bitmaps
  (`components/espix_display/font_console.c`, from the committed LVGL Terminus
  fonts by `tools/gen-console-font.py`): 384 glyphs a weight, 13 KB in all.
- **Box drawing and block elements as shapes** (`espix_vt_draw_shape`), so lines
  meet across cells -- the motd's antenna is whole and htop's frames join.
- **A scroll of the whole screen is a copy**: the canvas moves the rows and a
  viewer gets a CopyRect, so only the uncovered row is drawn.
- **The cursor is drawn last**, once a write has been drawn, never at
  libvterm's cursor callback: that fires while the scrolls it implies are still
  pending, and drawing then would put post-scroll cells on pre-scroll pixels.
- **The grid is the canvas's size** (98x37 at 800x600, 159x44 at 1280x720), and
  follows it when the display is resized. With the alternate screen it is about
  145 KB of PSRAM at 800x600 while a viewer is attached.

Keys go through libvterm too, so an app in keypad mode gets `ESC O A` for Up.
Control characters are synthesised from modifiers, because an RFB `KeyEvent`
carries a keysym and no modifier field: Ctrl-C arrives as Control, then `c`.
libvterm answers an app's queries (cursor position, device attributes) through
the tty.

**The editor's own probe is answered before libvterm sees it.** An RFB viewer is
a framebuffer, so on this side espix *is* the terminal, and nothing else will
answer. `esp_linenoise` finds the terminal by sending `ESC[5n` and reading the
reply, so with nobody answering it waits for ever inside `create_instance()` --
before a frame is ever sent, which is what a black screen was. It wants exactly
`ESC[0n` within 500 ms; without it, it concludes the terminal is dumb and turns
line editing and history off. `espix_term` answers it, because the probe is sent
before any emulator could.

Three preconditions when starting the editor here, each of which cost a bug:

- **The tty and its lock must exist before `esp_linenoise_create_instance()`.**
  The instance sends its query at creation, and the reply is read back ahead
  of any key: a query the editor itself sent is answered from a buffer its read
  callback drains first, and one an app sent goes into the tty as typed input.
- **Never call `esp_linenoise_probe()`.** It `fcntl()`s the descriptor, and the
  descriptor here is a key rather than a terminal: both callbacks are supplied
  and nothing reads or writes it.
- **The terminal is a tty** (`components/espix_tty`), as the serial console's
  and an SSH session's are: the viewer's keys go into it, its line discipline
  does ICRNL, echo and the signal keys, and the editor reads it in its own mode
  around each prompt. `Ctrl-C` at the prompt is the editor's `EAGAIN` --
  abandon the line -- not end of input; treating the two alike drops the
  console on Ctrl-C, which no other shell does.

## The desktop

`components/espix_desktop` is a screen owner like the console. LVGL 9.6
(`components/espix_lvgl`) draws everything inside a surface; espix's own
compositor does everything between surfaces. Both are build options,
`CONFIG_ESPIX_DESKTOP` and `CONFIG_ESPIX_LVGL`, on by default: what is linked
costs PSRAM on both chips whether it runs or not, about 290 KB for the desktop
(see KNOWN-ISSUES), and without them a screen has the console and full-screen
apps.

```
 apps: terminal, files, photo, music, video, settings, about       apps/
        | LVGL objects in a window's content area
 shell: windows and chrome, taskbar, start menu, icons, dialogs    window.c input.c shell/
        | one lv_display per surface, DIRECT into its pixels; a flush is damage
 compositor: z-order, damage, repair, copies, overlays, cursor     compositor.c
        | PPA blits on the S31, software on the S3
 espix_display: canvas, owner, RFB, image and JPEG, the PPA arbiter
```

- **Every surface is an LVGL display.** A window, the taskbar, the start menu
  and the icon column each own an RGB565 surface in PSRAM and an `lv_display` in
  DIRECT mode whose one buffer is that surface. LVGL redraws only what was
  invalidated, in place, and its flush becomes compositor damage for that
  surface. A layer is shown after its first complete flush, so nothing appears
  half drawn. A window's title bar and buttons are LVGL objects in its own
  surface: decorations are the server's, as on a desktop with no client-side
  ones.
- **A move is a copy, never a redraw.** Moving, raising or restacking a layer is
  a blit from surfaces that already hold their content, and the backend is told
  which rectangle moved, so a viewer gets a CopyRect. Where no layer covers the
  screen it is a fill: the background is a colour, not a surface.
- **Each damaged pixel is written once.** Every layer is opaque, so the
  compositor works from the top layer down and gives each only what no layer
  above it covers, as X's clip lists do; drawn bottom-up, a pixel was written
  once per layer over it. On the S3, dragging a window across three others:
  4.5-5.5 ms a frame against 8.3-9.8, for 1.0 writes a damaged pixel against
  1.95.
- **Overlays draw what LVGL does not.** A video frame or a photo is composited
  from its own buffer, and if it came from a JPEG the backend sends that JPEG.
- **An app's window is an overlay too** (`appwin.c`, over
  `espix_gfx_wm.h`). `espix_gfx_open_window()` asks the desktop for a window
  with a content size; the frame is a desktop window like any other, and its
  content an overlay drawn from a buffer the kernel holds for the app -- on the
  S3 the app draws in it, on the S31 present copies the app's own surface in.
  The window's surface is its title bar alone: a layer can be bigger than its
  surface, and what neither the surface nor the overlay covers -- the border
  down the sides and along the bottom -- the compositor fills in the border's
  colour, so the content is not kept twice.
  A present only wakes the desktop, which takes the damage on its own task, so
  the app never waits on the desktop lock; the two flag who is drawing and who
  is copying under a spinlock, and the desktop fills a part the app is drawing
  with the window colour until the app's next present. The content takes the
  pointer and keys from LVGL and sends them to the app's queue, with a LEAVE
  when the pointer goes and a FOCUS when the keyboard comes or goes. A resize gives
  the app a new buffer with the old pixels in its corner -- at once when it is
  not drawing, else at its next present -- and an `ESPIX_INPUT_RESIZE`; past the
  buffer's edge the desktop fills until the app has drawn at the new size. The
  buffer comes first: with no room for it the window keeps its size.
  Without a desktop on screen the same call takes the screen.
- **An app learns when its frame was taken.** The canvas counts its changes
  (`espix_canvas_seq()`) and the encoder marks how far it has taken them, which
  is as far as a viewer has asked. A screen app's present, or the desktop's
  composite of a window's commit, records the count it made; the app gets
  `ESPIX_INPUT_FRAME` once the encoder is past it, at once with no viewer, and
  a hidden window's waits until it is shown. That is a frame callback paced by
  the viewer, which the LVGL driver waits on with `LV_ESPIX_PACE=1`.
- **The pointer is never in the canvas.** The canvas holds it as a sprite and
  a place (`espix_canvas_cursor_shape`, `_at`), and each backend draws it. A
  viewer that offers RFB's Cursor pseudo-encoding is sent the shape whenever
  it changes and draws the pointer itself, so its own moves send nothing (a
  50-move sweep: 1 KB against 24 KB drawn in), and PointerPos tells it where
  a local mouse put it; for any other viewer the encoder draws the sprite into
  each tile it sends, and a move is damage where the pointer was and is. A
  viewer moves the sprite it was sent along with a CopyRect, so the backend
  sends those two boxes again after a copy the pointer did not move with. A
  new owner of the screen starts with the pointer hidden. It has five shapes,
  each a black body with a white rim and its own hotspot: the arrow, and the
  four resize arrows (↔, ↕ and the two diagonals) over a window's edges and
  corners.
- **One task calls LVGL.** `espix:desktop` owns every LVGL object. Input,
  timers and requests from other tasks arrive on the task's queue
  (`espix_desktop_post()`); each turn drains the queue, runs LVGL's timers, and
  composites the damage. Pointer moves are coalesced, and a long batch yields so
  a viewer keeps getting frames. `desktop start`, `stop`, `open`, `ls`, `bench`
  and `redraw` run on that task and are waited for. LVGL is built on FreeRTOS
  for one reason: two drawing threads, so a large redraw uses both cores. They
  only render what a refresh hands them, and the refresh waits for them.
  `desktop stop` deinitialises LVGL, and the threads' stacks go with it.
- **Input goes to the layer under the pointer**, and a press stays with the
  layer that took it until the release. A press on a title bar drags; a double
  press there maximises. A window's edges and corners resize it: the grab zone
  is 4 pixels outside the 1-pixel border and 3 inside, a corner's reaching 14
  along both edges; while the press is held the compositor draws the new bounds
  as an outline over everything, and the release resizes once -- a live resize
  would redraw the window's LVGL at every motion. A window its owner keeps one
  size (`desk_win_set_fixed()`) has neither the zones nor maximise. Keys go to the focused window: its own key handler
  first (the terminal, video), then LVGL's keypad and focus group. The wheel
  scrolls whatever scrolls under the pointer, and a press within 12 pixels of a
  scrollable object's right edge drags its scrollbar.
- **Apps are a table** (`apps/registry.c`): a name, a label, an icon, whether
  the start menu lists it, and the file extensions it opens. `desktop open
  <name>` opens one, `desktop open <path>` opens a file with whatever claims its
  extension, and Files does the same on a double click.
- **Programs on the filesystem come from desktop entries** (`launchers.c`,
  apps/README): the start menu's Applications, a menu that flies out to the
  right when pointed at, lists `/usr/share/applications` and
  `~/.local/share/applications`, read again when the start menu opens if either
  changed, and the icon column shows `~/Desktop`'s entries, then the volumes
  mounted for esp under `/mnt` or `/media`. The column looks again every 5
  seconds, but at files only when something has been written since it last
  did (`espix_fs_changes()`): a `stat` there opens the file to read the mode
  rule's ELF magic, and the look cost an idle desktop 60-90 ms of its task
  every 5 seconds.
- **Fonts and icons are generated.** Inter for the interface (12 to 20 px),
  DejaVu Sans Mono for the terminal (an 8x17 cell), Lucide for icons, rendered
  at 4 bits per pixel by `lv_font_conv` (`tools/gen-fonts.sh`) and committed
  under `components/espix_lvgl/fonts/` with their licences, so a build needs no
  Node. Only what the code names is linked: the 16 and 20 px UI sizes and
  Terminus are generated and cost nothing until something uses them. Colours,
  metrics and styles are in `theme.c`.
- **`desktop ls`** prints each window (title, position, size, focused or
  minimised), the taskbar's buttons, the start menu's rows while it is open, and
  the icons. Tests find what to click there rather than hard-coding coordinates.

### Drawing a window, measured

`desktop bench` draws each open window whole, five times in each way there is
to draw it, and prints the fastest. With a terminal, Settings, About and Files
on the home directory open, 800x600, two drawing threads, LVGL at `-O2`:

| window | S31 | + PPA fills | partial | S3 | partial |
|---|---|---|---|---|---|
| Terminal 654x444 | 23.9 ms | **22.7** | 76.3 | **50.0** | 82.3 |
| Settings 602x468 | 15.9 | **13.9** | 67.8 | **35.1** | 78.2 |
| Files 642x468 | 18.9 | **17.0** | 103.8 | **37.8** | 90.6 |
| About 322x178 | 3.1 | **3.1** | 9.3 | **6.8** | 10.3 |

- **LVGL is built at `-O2`**, as an app's is, while the rest of the firmware
  keeps IDF's `-Og`: 4-13% off a window on the S31, 1-3% on the S3, for 12 KB
  of code. The S3's drawing waits on PSRAM more than on its CPU.
- **SIMD does not pay on the S3.** esp_lvgl_port's PIE fill and image copy,
  through `LV_DRAW_SW_ASM_CUSTOM`, made a window up to 8% slower with one
  drawing thread, and 24% slower with two, since a task's first PIE
  instruction pins it to that core and both threads landed on one. Those
  routines are made for draw buffers in internal RAM; these draw into PSRAM.

- **The PPA takes LVGL's large fills on the S31** (`components/espix_lvgl/draw_ppa.c`):
  opaque, square-cornered, 2048 pixels or more, in a display's own surface,
  through espix's arbitrated fill rather than LVGL's stock PPA unit, which waits
  for ever, bypasses the arbiter and sends a 32x32 fill to an engine four times
  slower than the CPU there. It waits while the drawing threads draw, because
  its cache maintenance covers whole rows, so beside them it only takes fills
  of 64k pixels or more -- a window's background -- and gains 6-12%; smaller
  ones cost more in stalled threads than they save.
- **Two drawing threads** take 28-33% on the S31 and 10-22% on the S3, for two
  6 KiB stacks of internal RAM (each peaked under 2 KiB).
- **Partial rendering loses on both.** A 16 KiB internal buffer, copied into the
  surface on flush, re-walks the widget tree for every band it draws, and that
  costs more than PSRAM saves even on the S3. Every display draws straight into
  its surface.

### The terminal

The desktop's terminal is libvterm 0.3.3 (`components/libvterm`, MIT) drawing
into an LVGL widget. `espix_term` still runs the session -- the tty and its line
discipline, the line editor, the shell -- and hands its raw output to the
window, which feeds libvterm: xterm's scroll regions, the alternate screen,
insert and delete line, UTF-8, 256 and 24-bit colour. That is what lets htop and
nano draw as they do over SSH. On screen:

- text in runs of one style, through LVGL's label drawing, anti-aliased;
- box drawing and block elements as rectangles on exact cell boundaries, so
  lines join;
- colours through a 256-entry RGB565 table, with the Tango palette for the
  first sixteen;
- a block cursor, an outline while the window is not focused;
- scrollback by wheel, scrollbar or Shift+PgUp/PgDn: 1000 lines with 8 MB of
  PSRAM or more, 300 below that;
- lines that rewrap when the window's width changes (libvterm's reflow): a
  narrowed window wraps a long line onto more rows rather than cutting it, and
  widened its rows join again. With the prompt on the last row, the screen keeps
  it there, lines leaving for the scrollback and coming back from it as rows are
  needed or freed; with the prompt higher up, the lines stay at the top.

Output is drained once a frame (14 ms) in chunks of up to 2 KiB, the window
brought up to date before each. When libvterm scrolls the whole screen, the
window moves its surface's rows and the compositor sends the move as a
CopyRect, so a scrolling listing costs a copy and one new line per scroll. A
copy is only right if everything under it was right first, so the compositor
composites what is waiting before the rows move, and the canvas carries damage
not yet sent along with the move (`damage_carry()` in `display.c`); a second
move before the next update turns the first into pixels rather than merging
them, which only a dragged window may do. 63-desktop-term holds it to that: a
viewer's picture after scrolling output equals a full frame, and the screen
equals one drawn afresh (`desktop redraw`).

`exit` closes the window: a terminal window runs one session
(`espix_term_once()`), where the on-screen console starts another, as a getty
does.

The line editor asks the terminal `ESC[5n` when a session starts. `espix_term`
answers it before the window sees it, because the window is drawn on the very
task that question would block. The on-screen console is still `espix_term`'s
own grid, in font8x8.

## What the S31 gives us

From `soc_caps.h` for `esp32s31`:

| Capability | Symbol | Where it goes |
|---|---|---|
| PPA: SRM, BLEND, FILL | `SOC_PPA_SUPPORTED` | fills, blits, scaling, rotation, alpha, colour convert |
| JPEG decode + encode | `SOC_JPEG_CODEC_SUPPORTED` | decoding a picture into a surface; the encoder is not wired up |
| 2D-DMA | `SOC_DMA2D_SUPPORTED` | rectangle copies without the CPU |
| LCD_CAM: RGB, I80, camera | `SOC_LCDCAM_*_SUPPORTED` | a real panel later; the camera is a separate prize |
| CORDIC | `SOC_CORDIC_SUPPORTED` | sin/cos/atan2 for rotation, gradients, arcs |
| USB OTG host | `SOC_USB_OTG_SUPPORTED` | the real keyboard and mouse |

`miniz` is already in `esp_rom`, so zlib/deflate (and therefore the Tight
encoding) needs no new dependency when it is wanted.

## The encoding ladder

This is the part that decides whether the thing is usable, and it is where the
accelerators earn their keep.

Raw RFB sends uncompressed pixels: an 800x600 desktop at 32bpp is 1.9 MiB per
frame. Over WiFi that is a slideshow. So:

1. **Raw** (encoding 0) -- mandatory, implemented. The fallback, and the
   reference the others are measured against.
2. **CopyRect** (encoding 1) -- implemented. A rectangle the client already
   has, somewhere else: a dragged window, a scrolled terminal. Sixteen bytes.
3. **Hextile** (encoding 5) -- implemented, and chosen whenever a client
   offers it, whatever the client's order. A uniform 16x16 tile costs five
   bytes instead of 512, and a tile that is flat plus an edge or a line of text
   is a background and subrectangles.
4. **ZRLE** (encoding 16) -- implemented, for a client that offers it without
   Hextile. 64x64 tiles, each a solid colour, a palette of up to 16 with packed
   indices, a palette with runs, plain runs, or raw, then deflated by the ROM's
   miniz with one zlib stream per connection, so the dictionary carries from
   one update to the next. It is the smaller and the dearer: an 800x600 desktop
   sent whole is 12-15 KB against Hextile's 58-69, but takes 119 ms against 66
   on the S3 and 87 against 50 on the S31, which pays only on a link slower
   than about 10 Mbit/s. Its tile scratch is in internal RAM where there is
   room; deflate's 300 KB of state cannot be, and its RLE-only mode was slower
   and larger.
5. **JPEG via Tight** (encoding 7 with a quality level) -- implemented, for
   photographic content and only for a client that allowed a lossy level. A
   classifier picks per rectangle by colours and edges, the hardware codec
   encodes (so only on a chip that has one), and a picture that was a JPEG to
   begin with -- a photo or a video frame composited as an overlay -- is sent
   as its own bytes. A screen owner that draws its own interface declares
   itself `lossless` (`espix_screen_t`) and the classifier is skipped for
   everything else: anti-aliased text classifies as photographic and came out
   blurred.
6. **PPA SRM** then does the crop, the scale to the client's size, and the
   RGB565 to RGB888/YUV conversion on the way in -- the CPU loop in
   `row_to_pf()` is precisely what it replaces. That loop already has two fast
   paths: RGB565 copies straight through when a client accepts the format
   `ServerInit` advertised, and 32bpp rgb888 (what every desktop client asks
   for) skips the division entirely. The 8bpp 3-3-2 that a phone picks still
   walks the general scale, three multiplies per pixel -- deliberately left
   alone until something shows it matters, because at 480k pixels a frame it is
   milliseconds and nothing like the audio decoder's memory wall.

## What it costs

`display bench` times the two operations an accelerator replaces -- a rectangle
fill and a rectangle blit -- at five sizes, two below the accelerator's
break-even and three above it. Megapixels per second, not
megabytes: bytes per pixel is a convention and pixels are not.

Every number below was measured on the board named in its column, in the same
run as the others in that row. A number from another chip is not a comparison,
which is why the harness measures both paths on one board rather than quoting
two.

| | 32x32 | 64x64 | 128x128 | 256x256 | 800x600 |
|---|---|---|---|---|---|
| **S31 fill, software** | 59.9 | 62.0 | 62.5 | 37.8 | 37.8 |
| **S31 fill, PPA FILL** | 14.9 | 42.8 | 76.5 | 96.0 | **105.1** |
| **S3 fill, software** | 98 | 108 | 106 | 17.5 | 17.3 |
| **S31 blit, software** | 25.3 | 25.9 | 26.1 | 17.2 | 17.2 |
| **S31 blit, PPA SRM** | 7.9 | 20.0 | 37.1 | 47.6 | **49.2** |
| **S3 blit, software** | 18.3 | 20.8 | 10.5 | 10.4 | 10.4 |

Mpx/s, higher is better. A dash is a row that has not been measured yet rather
than one that is slow.

Three more rows are not primitives at all, but the work the desktop actually
does, so they are quoted in milliseconds rather than in rates:

| | size | S31 software | S31 accelerated | | S3 software |
|---|---|---|---|---|---|
| **repaint** -- background, then both windows | 800x600 | 19.1 ms | **7.1 ms** | 2.7x | 37.8 ms |
| **window content** -- frame, title, 20x56 of text | 456x186 | 7.3 ms | **6.3 ms** | 1.2x | 12.3 ms |
| **jpeg decode** -- the viewer's 23 KB test.jpg | 480x330 | 116.7 ms | **12.4 ms** | 9.4x | 123 ms |

The S3 has no accelerated column to compare with, so its figures are what its
software path costs: a full repaint is 37.8 ms against the S31's 7.1 ms, and a
window 12.3 ms against 6.3. That is the whole of what a PPA buys on this
workload -- roughly 5x on the repaint, 2x on a window -- and it is why the S3
desktop moves at about 26 frames a second on a full redraw where the S31's does
140.

There is one more operation, neither a fill nor a blit, because it is what the
encoder does once per emitted pixel: **RGB565 to ARGB8888**, the conversion an
RFB update pays when the client asks for 32bpp.

| | 32x32 | 128x128 | 456x186 | 800x600 |
|---|---|---|---|---|
| **S31 convert, software** | 12.2 | 8.5 | 8.5 | 8.5 |
| **S31 convert, PPA SRM** | 9.2 | 35.9 | 39.0 | **42.1** |

The S3 has no convert row: that operation exists to compare the two paths,
and there is only one on a chip with neither accelerator.

Mpx/s. PPA loses below about 64x64 -- its per-transaction cost is fixed -- and
wins 4-5x above it. It is **not** a drop-in: PPA expands 565 as `v << 3` where the
software path replicates the top bits (`(v << 3) | (v >> 2)`), so it rounds by up
to 7/255, and the bench says so rather than calling it verified-equal. Wiring it
in also means a copy of the canvas in the *client's* format, which the encoder
no longer makes, and the Hextile subrect scan on 32-bit pixels instead of
RGB565 -- a second encoder path. After the subrect change the conversion only dominates for a full frame or
a photograph (the initial 800x600 frame's encode is ~66 ms, most of it this
conversion), not for a drag. So it stays a measured option rather than a change:
the number is here so the decision can be made with it.

And one number that is not a row, because it is not a primitive: **a window
drag**. Moving a window is the desktop's most obvious interaction and was its
worst, at **301,380 bytes per four-pixel motion** -- the union of where the window
was and where it went, with the window's own text in it, as Hextile.

It is **8,048** now, which is 37x, and the reason is a protocol feature rather
than a faster loop: RFC 6143's **CopyRect**. A dragged window is not new pixels,
it is the same pixels somewhere else, and a client that already has them can be
told to move them -- sixteen bytes against a hundred kilobytes. The desktop says
which rectangle moved and where from; the backend sends that as a copy and
subtracts it from the damage so the pixels are not sent twice.

Which is worth a note on how the number was found, because the first measurement
said something else. The test client asked for a *full* frame after every motion,
so every motion was answered with the whole canvas and cost what a whole canvas
costs -- 198 KiB, which looked like a plausible bad number and was really a
measurement of the harness. A viewer keeps one incremental request outstanding
and paints into a framebuffer it already has; the harness does that now, and the
real figure is the 301,380 above. Measured on the S31, and checked rather than
assumed: after a drag, a framebuffer built entirely from incremental updates and
copies agrees with a raw full frame to the pixel, 0 of 480,000.

The copy then had a second cost that only a timeline showed. Measured with
SystemView on the board (docs/PROFILING.md), a drag motion that did use CopyRect
still sent ~190 KB: the copy moved only where the old and new window **overlapped**,
so the newly exposed side of the window went as pixels as well. RFC 6143 puts no
overlap requirement on CopyRect -- the client's framebuffer holds the whole window
at its previous position -- so the copy is now the window clipped to the canvas,
with the two ends clipped by the same amount. The same drag went from **9.4 MB to
2.05 MB**, the wire from **67% to 34%** of update time, and the encode tail
disappeared. The clip is the same one that keeps the source inside the framebuffer
for the client that once refused "Source rect 513x247 at 292,43 exceeds
framebuffer 800x600", so a window crossing the screen edge still copies the part
present before and after.

The remaining pixel cost was in the encoder. Hextile had only two tile forms --
one colour, or raw -- so any tile that was not perfectly flat cost its full 1024
bytes, and a drag's exposed strip is full of tiles that are flat *plus* a window
edge or a line of text. The encoder now emits Hextile's subrect form (RFC 6143
7.7.4): a background plus a list of monochrome or coloured subrectangles, falling
back to raw whenever that would be larger. On the same drag the traffic went from
**3.66 MB to 0.72 MB**, the wire from **37% to 19%** of update time, and encode
CPU went *down* rather than up -- only the subrect pixels are converted, not every
pixel of every non-flat tile. Photographic tiles are the case it does not help:
the scan finds many runs, loses to raw, and is wasted work.

The JPEG row is the one row that needs an input rather than a size: decoding is
not an operation to sweep, it is the whole of one file, so `display bench [jpeg]`
takes a path and defaults to the picture the launcher opens. It is absent when
there is no file to read, and absent on a target with no codec -- where it would
be the software number twice.

**Its "accelerated" column is the codec, and it is verified the same way,
against the software path rather than against the last run's numbers.** The two
decoders do not produce identical pixels and should not be expected to: they
differ in IDCT rounding and in how chroma is upsampled, and on a photograph that
is a few steps on a small minority of pixels. So the check is a count -- the
percentage of pixels whose channels are each within 16 of 255 of the software
path's -- and it reads **98%**. A wrong byte order, a wrong row pitch, or the
visible width taken from the MCU-padded one drops it to near zero, which is what
the threshold is for.

`repaint` is what a window move costs, because occlusion means what was
underneath is no longer known. `window content` is what one window costs on top
of that, drawn as font8x8 draws it: the frame, the title, the outline, and a
grid of text.

**The second row is the one that explained a slow drag, and it is not about the
accelerator.** Only the fills have an accelerated path: the glyphs are drawn
pixel by pixel by the CPU and nothing here touches them. So the accelerator
removes 2.9 ms of 11.2 and cannot reach the other 8.3, which is 20 rows of 56
8x8 glyphs -- 71,680 pixels written one branch at a time.

**That row is now mostly a bound rather than a routine cost, because the answer
was to draw fewer glyphs.** A window whose owner says which region changed is
redrawn in that region and no other, the terminal turns that into the two cells a
keystroke can touch, and a *structural* repaint -- a move, a raise -- no longer
repaints any surface at all: they already hold their content. So the two rows
above describe the work that used to be inside a drag motion and is not any more.

| | before | after |
|---|---|---|
| a drag motion | repaint + both window rows, ~21 ms | the repaint row, **7.1 ms** |
| a keystroke | one window row, ~11.2 ms | two cells, ~0.1 ms |

Those two "after" figures are arithmetic on measured rows rather than measurements
of the drag itself, and the difference matters. **The drag cannot be timed from a
VNC client**: 108 ms a motion either side of the change, because the number is the
full-frame send over WiFi and not the repaint. A client-side timing here measures
the network, so the only honest claims about a drag are the ones the benchmark
rows support.

**The crossover is the interesting part, and it is why the sizes run below it.**
PPA costs a fixed ~57 µs per transaction -- descriptor setup, the DMA start, and
waiting for completion -- where the software loop costs ~36 ns per pixel and
nothing else. So at 32x32 the accelerator is *slower* (0.55x), at 64x64 it is
1.5x, and by 800x600 it is 4.8x. `PPA_MIN_PIXELS` is 2048, between the two
measured points, and it matters because that range is where most of what a
desktop draws lives: a cursor, a character cell, a small icon. The accelerator
is not a blanket win and the threshold is not a guess.

**The software numbers are flat, which is the other half of it.** 26 to 28 Mpx/s
across a 470-fold range in size, because a loop has no fixed cost to amortise.
The accelerated column climbs with size for exactly the same reason, and the two
curves are what make the threshold a number rather than a preference.

**Every accelerated number is verified against the pixels before it is timed.** A
fast wrong answer is worse than a slow right one, and the failure modes here are
quiet: a cache that was not written back, an offset off by one, a colour mode
that is nearly right. It earned its keep immediately -- the first PPA run
reported `FAILED verification`, and the mismatch said why: `fill_color_val` is
documented as "a raw 32-bit value, the interpretation depends on fill_cm", which
reads as though RGB565 means an RGB565 word. It does not. The hardware takes
0x00RRGGBB and converts, so 0xABCD landed as 0x0559 -- R=0, G=0xAB, B=0xCD in
RGB565 is exactly that. Without the check the table above would have been four
times faster and wrong.

**The S3 has no accelerated row, and that is the design rather than a gap.** It
has no PPA, no 2D-DMA and no JPEG codec at all -- `SOC_PPA_SUPPORTED`,
`SOC_DMA2D_SUPPORTED` and `SOC_JPEG_CODEC_SUPPORTED` are simply absent from its
`soc_caps.h`, where the S31 and the P4 have all three. So on the S3 the software
path is not a fallback that nobody exercises: it is the implementation, and
every target keeps it for exactly that reason.

**The repaint is the row that decides something: 31.5 ms to 7.3 ms, 4.3x.** A
full repaint is what a window move costs, because occlusion means what was
underneath is no longer known. At 31.5 ms it is 32 updates a second at best, so
a drag is a slideshow; at 7.3 ms it is 137, so a drag is a drag. That is the
number the accelerators were wanted for, and it is the desktop's own shape
rather than a primitive's.

**The striding matters more than the size, and this row got it wrong first.**
Blitting a *contiguous* window surface *into* a strided canvas -- which is what
a compositor does -- is a different operation from copying a block *out of* a
wider buffer, where the source is strided. The first version of this row
measured the second, and reported 2.1x where the truth is 4.3x. Both are
checked now, because a block offset that is off by one and a row pitch that is
wrong look identical from the outside.

**The software loop is memory-bound, which is why the accelerator can win at
all.** A blit runs at about half a fill's rate -- 10.6 against 21.7 Mpx/s at
800x600 -- exactly what a copy that reads *and* writes should do against one that
only writes. There is no arithmetic left to remove; what PPA and 2D-DMA bring is
a better route to the memory, not fewer instructions, and the 4.8x says the route
was the problem.

**And a full-screen software fill is 20 ms**, which is the number that decides
whether repainting everything when a window moves is acceptable: at 50 Hz it is
the whole frame budget, so it is fine for a click and hopeless for a drag. PPA
makes it 4.5 ms, which is a drag. See [Milestones](#milestones).

## Milestones

**M0 -- the server, no acceleration.** *Done.* TCP on 5900, RFB 3.3 and
3.7/3.8 -- both, because the two real clients here each pick one -- security
type None and VNC authentication, `SetPixelFormat` / `SetEncodings` /
`FramebufferUpdateRequest` / `KeyEvent` / `PointerEvent` / `ClientCutText`,
raw and Hextile encoders, dirty-rectangle updates.

**M1 -- a desktop worth looking at.** *Done.* A solid background, a cursor
drawn server-side, a placeholder desktop, and an embedded 8x8
bitmap font (no freetype). One thing sits beside this milestone rather than in
it, because it was not obvious it came first: the **on-screen console** above.
It is what makes the screen useful before there is any GUI at all, and it is
the reason a VNC client with no desktop running still gives you a shell.

**M2 -- the accelerators.** PPA FILL for clears, PPA SRM for blit/scale/convert,
DMA2D for moves, JPEG for encode. Each one benchmarked against the CPU path it
replaces, with the VNC client as the visual check. This is the milestone that
answers "what do we actually need from these peripherals".

**M3 -- a surface and compositor contract.** *Done, except the last two.*
Surfaces, z-order, focus, a cursor layer and a window-manager API kept
deliberately thin. Alpha via PPA BLEND is still unwritten, for the usual reason:
nothing has needed it yet.

**M4 -- the first real app: an image viewer.** *Done.* It is the purest
JPEG-accelerated demo and it needs no text-input model, which makes it the right
first application -- before the file browser, the audio player, and the text
editor.

**M5 -- the shell around the apps.** *Done.* A taskbar with a start menu, a
button per window in the order the windows were opened, and a clock; the apps
-- files, photos, music, video, a terminal, settings; and desktop icons that
double-click into full-screen programs. All of it is drawn by LVGL on the
compositor M3 built: see [The desktop](#the-desktop).

A full-screen program is the one thing that leaves the desktop. It claims the
screen through `espix_gfx` (see `apps/README.md`), the desktop stops being the
owner for as long as it runs, and a waiter reclaims it when the app exits or is killed. Two
details are load-bearing. The canvas lock is **orphaned** rather than
force-released if an app dies holding it, because a FreeRTOS mutex walks its
holder's TCB on the next give and that TCB is gone. And the desktop resets its
pointer state on reclaim, because the click that launched the app delivered its
*release* to the app -- without that, the first click after every app is read as
a button that never came up and is swallowed.

## Using it

```
espix> vnc start              # 800x600 canvas + desktop, listening on 5900
espix> vnc status             # port, clients, authentication, and the address to use
espix> vnc password espix     # require VNC authentication from the next client
espix> vnc nopassword         # back to no authentication
espix> vnc stop               # stops the listener and frees the canvas

espix> display start          # the canvas alone: what a panel or local input uses
espix> desktop start          # the desktop; stop, status as you would expect
espix> desktop open files     # an app by name, or a file by its path
espix> desktop ls             # every window, button, menu row and icon, and where
espix> desktop bench          # each window drawn whole, in each way there is to draw it
espix> desktop redraw         # everything drawn and composited afresh ('comp': composited only)
espix> display size 1024x768  # live resize; the viewer resizes, it does not reconnect
```

### Resizing, live

`display size <w>x<h>` reallocates the canvas in place and tells an attached
viewer, so the client resizes its framebuffer on the *same connection* -- no
reconnect, no reboot. The desktop re-clamps its windows into the new bounds (the
same keep-a-strip-visible rule a drag uses) and repaints; window surfaces are
per-window, so they survive untouched.

There are two pseudo-encodings for this and which one is used is the client's to
say. **ExtendedDesktopSize** (-308) carries the screen list, and is what TigerVNC
speaks. **DesktopSize** (-223) is the older one -- a rectangle whose width and
height *are* the new size and which carries no payload -- and it is what RealVNC's
viewer speaks; measured here, RealVNC offers that and *not* ExtendedDesktopSize. A
client that offered neither cannot be resized in place, so it is dropped instead
and reconnects at the new size -- ServerInit is only ever sent once. Every client
that connects logs the encoding numbers it offered, because which of these it
speaks is otherwise a guess made twice.

The size is remembered in /etc/display.conf, so it survives a reboot. The
on-screen console's grid follows the canvas, its lines rewrapping as the
desktop terminal's do.

### A full-screen app's own mode

A screen may declare the canvas it wants to itself, and the gfx ABI passes it
through: `espix_gfx_open_mode(w, h)` -- a separate entry point rather than two
more arguments on `espix_gfx_open()`, because the two are resolved by name and
an already-built app would otherwise hand two registers of whatever to the
display as its mode. It is applied when the screen claims
the canvas and put back when it releases, and it is **never** written to
/etc/display.conf -- this is the running app's video mode, not the user's desktop
resolution. That is the whole of how a game gets a cheap pipeline while the
desktop keeps the size that was chosen for it:

    desktop at 800x600  ->  Doom opens at 320x240  ->  800x600 again on exit

Doom asks for **320x240**, not the 320x200 it renders into. Its pixels are not
square, and 240 is the height that puts them back at 4:3 on a display whose
pixels are; the scaler stretches the 320x200 surface to fill it. `0, 0` means
"leave the canvas as it is", which is what plasma passes -- being a small surface
scaled up is the point of that one.

What the viewer does with a canvas smaller than its window is not the server's to
decide: RFB has no "scale this framebuffer" message, so a client with no scaling
option shows a 320x240 canvas in a 320x240 window. RealVNC's viewer scales to the
window and keeps it; TigerVNC's macOS viewer has no scaling at all and the window
follows the framebuffer.

There is a password out of the box, so there is nothing to set up: it is the
built-in default `espix`. That default is **public**, and deliberately so -- it
exists so that a client which insists on a password works with no ceremony, not
to keep anyone out. macOS Screen Sharing is that client; against security type
None it waits for a challenge that never comes until it gives up. Two
consequences, and only the first is obvious:

- The 3.3 handshake (Screen Sharing) is dictated VNC authentication, and
  `espix` connects it.
- The 3.7+ handshake offers **both** types, None first. So TigerVNC and RealVNC
  keep connecting without a password, and a viewer that wants to authenticate
  can take the second entry.

Which means, bluntly: **the password here is a compatibility mechanism, not a
security boundary.** A client that can choose will choose None, and the default
is printed on this page. Narrowing the list to type 2 alone is a one-line change
once there is something worth protecting.

`vnc password <pw>` replaces the default, and `vnc nopassword` turns
authentication off for the rest of the boot. Only the eight-byte DES key is
stored (`/etc/vnc.key`, 0600, read back at `vnc start`), never the password --
and it is a password equivalent, which is what RFB type 2 requires and what
every VNC server keeps on disk.

### For a network you do not control

Tunnel it rather than adding a security type:

    ssh -N -L 5900:127.0.0.1:5900 esp@192.168.110.254

then point the VNC client at `localhost:5900`. espix already runs an SSH server
with a real key exchange and a host key, so this needs no certificate to manage
and covers *every* client -- including macOS Screen Sharing, which has no
VeNCrypt at all -- because from the client's side it is connecting to localhost.

The `-N` matters. espix's sshd carries one channel per connection, so a forward
and a shell cannot share one; `ssh -L` without it is refused, with that as the
stated reason rather than a hang. See the SSH section of [ROADMAP](docs/ROADMAP.md)
for what closing that gap would take.

Then point any VNC client at `espix:5900` (or the address `vnc status` prints).
Nothing is allocated at boot: `vnc start` (or `display start`) creates the
canvas, and stopping gives all of it back. A client attaching when nothing owns
the screen gets the console; `desktop start` is how you ask for the desktop
instead.

## Clients, and what they need

Two clients were tried first, and both taught something.

- **TigerVNC** negotiates 3.8, security None, and switches itself to 32bpp
  rgb888; it works. On a Retina Mac it renders the framebuffer at one device
  pixel per framebuffer pixel into a window sized in *points*, so an 800x600
  desktop lands in the bottom-left quarter of an 800x600-point window. That is
  a client-side scaling quirk -- macOS puts the view origin at the bottom left,
  which is why it is the *bottom* quarter, and the server has no say in it.
  The log line to check is "client asks for WxH": if that reads 800x600, the
  size the server advertised is the size the client believes.
- **macOS Screen Sharing** opens with RFB **3.3**, not 3.8 (it falls back to
  3.3 whenever the server advertises 3.7 or 3.8). That is supported -- 3.3
  differs only in the security handshake, where the server dictates the type as
  one u32 rather than offering a list -- but it is the fussiest client here by
  some way, and both of its quirks are easy to get wrong in opposite directions.
  It will not connect without a password: against security type None it waits
  for a challenge that never comes, then times out. And after a *successful*
  VNC-auth exchange it does want the SecurityResult, unlike the None case --
  omit that and it waits ten seconds in exactly the same place, which is how the
  two got confused here. In return it is Retina-aware, which makes it the better
  client on a Mac.

## Known limitations

- **The desktop's program icons are a fixed list.** The built-in apps come from
  a table, but the icons for programs on the filesystem name plasma and doom;
  nothing installs a program with a description the desktop could list.
  Double-click runs one full-screen and the desktop reclaims the screen when it
  exits or is killed. A killed app that died holding the canvas
  leaves the canvas lock orphaned for the rest of the boot -- correct rather than
  mutually exclusive, which is the price of not wedging the board.
- **Files opens text, JPEG images, audio and MJPEG video, and nothing else
  yet.** It lists a directory with its subdirectories first and their sizes, and
  navigates by mouse, wheel and keyboard. The list is readdir's, at once; the
  sizes fill in from a task of their own, because a rootfs `stat` sniffs the
  file for its mode (ROADMAP); a places column holds home, the root,
  a few fixed directories and the mounted volumes, which appear as desktop icons
  too -- the way a stick is reached. Text opens in nano, in a terminal of its
  own; .jpg and .jpeg in Photo; .mp3, .wav, .aac and .flac in Music; .avi, .mjpg
  and .mjpeg in Video, which draws its controls over the bottom of the picture
  and takes space, r, f, Esc, `[` and `]` from the keyboard. Neither Files nor
  the desktop mounts anything itself.
- **The video player reads MJPEG, raw or in an AVI with PCM audio, and nothing
  else.** The JPEG codec is the only video decoder any of the targets has: the
  S31 and the P4 decode each frame in it, and the S3 in TJpgDec. An MPEG
  container is not close enough to reuse it -- inter-frame prediction is
  precisely what a JPEG decoder does not have. On the S31 a 640x480 frame
  decodes in **5-6 ms** and the player holds 24 fps. A viewer that accepts JPEG
  gets each frame as the file's own JPEG; one that does not gets it through the
  lossless encoder, which is then the limit.
- **A JPEG has to be baseline; a progressive one shows "no image".** The decoder
  every target keeps is TJpgDec in the ROM, which is baseline only, and the
  reason a file failed is logged. Worth knowing when producing a test image:
  macOS `sips` re-encodes a JPEG as progressive if the source was progressive,
  and a round trip through PNG is the quick way to get baseline out of it.
- **The on-screen console shows no scrollback,** and a viewer's console is its
  own: it is libvterm with the alternate screen, like the desktop's terminal,
  but what scrolls off the top is gone (the desktop's window keeps a thousand
  lines), and each viewer that connects gets a fresh console and session. The
  font is one bit per pixel, so text is crisp but not anti-aliased.
- **One client at a time**, like `sshd` for now: memory and failure isolation
  are worth proving with a single session before multiplying them.
- **Authentication is weak and not enforced against a client that can
  choose.** It is RFB security type 2: a single DES challenge-response (which is
  why there is a hand-written DES in `vnc_des.c` -- mbedtls 4.1.1 no longer
  ships one). It proves the client knows the password and protects nothing
  after the handshake. Because security type None is advertised alongside it, a
  client that prefers None gets it, and the default password is public. Real
  privacy needs TLS, which is a separate piece of work. Do not expose port 5900
  to a network you do not control.
- **The VNC password is independent of the account password.** RFB type 2
  carries no username, and a DES challenge cannot be checked against a hash, so
  the server needs a *key* rather than `/etc/passwd`. It ships with a public
  default instead of deriving one; making the two the same would mean storing a
  second password-derived secret beside the account, which is a change to
  espix_auth's on-disk format rather than to this component.
- **The canvas is a setting, not a build-time constant.** 800x600 RGB565
  (960 KiB) unless /etc/display.conf says otherwise, changed with
  `display size <w>x<h>` or the desktop's own Settings app, and carried across a
  reboot. A live client is resized in place with whichever resize
  pseudo-encoding it offered -- ExtendedDesktopSize, or the older DesktopSize --
  and one that offered neither is dropped to reconnect at the new size. An app
  may take the canvas at its own size while it runs: see "A full-screen app's own
  mode" above.
- **Colour-map clients are refused**, and the pixel format stays true colour.
  Every desktop client asks for true colour; this only affects a client that
  explicitly asks for a palette, and the log says so when it happens.
- **A cursor move is sent as damage**, so the client sees it as pixels rather
  than as a cursor layer. Correct, and it costs two small rectangles per move;
  the RFB cursor pseudo-encoding is the tidier answer later.
- **RFB is unencrypted and uncompressed at the transport.** It is for a LAN.
- **3.3, or 3.7 and up.** Both are served because the two real clients here
  each picked one; 3.4-3.6 is a version nobody shipped a viewer for.

## What the encoder costs, measured

The server reports its own split every hundred updates. The numbers below are a
game (Doom) at a 320x240 canvas -- which is a setting, not the 800x600 default,
so a viewer at another size should expect the numbers to move with it -- with one
viewer attached and one rect an update. First at the start of the optimization
round, then after it:

| | before | after |
|---|---|---|
| canvas copy | 3.5 ms | 3.3 ms |
| **encode** | **35 ms** | **26 ms** |
| of which the RRE analysis | 22 ms | 17.4 ms |
| of which emitting | 8 ms | 5.9 ms |
| wire | 12.1 ms | 11.9 ms |
| frame, server side | 50 ms | 41 ms |
| frame, as a viewer sees it | 71 ms / 13.9 fps | 63 ms / 15.8 fps |

That is a 20% gain, and it is a small gain for the work, which is the useful part
of the result. What the round established:

- **The firmware was built at -Og.** ESP-IDF's default, and it cost the two files
  on this path a fifth of their time. They are -O2 now (see the component's
  CMakeLists); the rest of the firmware is unchanged.
- **The analysis is the encoder.** 17.4 ms of the 26 is the run-and-subrect pass,
  against 5.9 ms of converting and writing. Any further work belongs there.
- **The vertical extension earns its keep.** Measured with a counter added for
  it: 119.5 colour runs a tile become 85.9 subrects, so removing it would cost
  about 28% more rectangles, and bytes.
- **Raw is not the answer.** Forcing the whole frame to Raw -- no analysis at all
  -- was measured: encode falls to 20.5 ms, but the wire rises from 12 to 22.5 ms
  and the bytes from 165 KiB to 300 KiB a frame, and the frame rate goes *down*
  (15.0 against 15.8 fps). The screen is dense; the RRE compression is worth more
  than the analysis costs.
- **The server is not the frame rate a viewer sees.** The mean time inside
  send() is 41 ms, so the server can produce about 24 updates a second. This
  harness's decoder is Python and adds about 21 ms a frame; a C viewer would see
  closer to the 24 than the 15.8 the test reports.

The emit counter used to include the socket flush it triggers, and the phase line
already called that wire -- so "emit" was reporting a third of the network as
encoder time. Both are counted in CPU cycles now, read from the cycle counter
rather than the timer, because two timer calls a tile were themselves part of
what they measured.

The engine is still not the problem: `doom -timedemo demo1` runs at 36-44 fps
with no viewer attached, which is rendering, palette conversion, surfacing and
present all in.

### The next lever: bands the client already has, and what it is worth

Keep the canvas as last *sent* per connection (`c->prev`, one canvas-sized PSRAM
buffer: 150 KiB at 320x240) and, before encoding the damaged region, drop every
sixteen-row band of it whose rows are byte-identical in the two. Bands are emitted *whole* when anything in them changed, so nothing can
be missed. Then update `prev` for the bands sent. If the band list would exceed
`ESPIX_DISPLAY_DAMAGE_MAX`, fall back to the damage rects unchanged rather than
merge them. `prev` wants the same treatment as `row`: allocated in
`connection_resize()` and in `rfb_serve()`, freed in the `done:` path, and
cleared on a resize because the client's framebuffer is new.

The earlier claim here -- that most of a frame is identical to the one the client
already has -- is **wrong for this game**, and measuring is what showed it. Doom
presents by scaling its surface onto the whole canvas, and it presents every
frame, so every tile row is damaged every frame. What is genuinely unchanged is
the status bar and whatever static part of the view there is, which is about 16%
of the rows, and the comparison costs a pass over the whole surface (the `memcmp`
is on two 153 KiB buffers, not the 0.3 ms guessed here). The net for a moving
game is small.

It is worth more where it was not aimed: the desktop, whose updates are small and
mostly static, and where skipping unchanged tiles skips the analysis outright.

Finishing the job later means one rect per *changed run of tiles* rather than per
band, which is the same comparison at finer granularity.

### What is left on the table

The analysis is 17.4 ms a frame, and it is ~18,000 cycles a tile for about 700
operations -- the cost is the memory, not the arithmetic. Three things follow,
none of them tried here:

- **Tighter damage from the presenter.** `espix_canvas_scale_surface()` damages
  the whole canvas because the scaler writes the whole canvas. A rect-aware
  present -- scale and damage only the part of the surface that changed -- would
  give the encoder less to look at, and the game knows which part of its screen
  it redrew.
- **The second core.** The encode is not memory-bandwidth-bound to the point of
  being serial (raw is; the analysis is not), so an encoder task on core 0
  alongside the one on core 1 could overlap two halves of the tile grid. It is
  the only remaining lever with a factor in it rather than a percentage.
- **A canvas the size of the game.** Doom's own framebuffer is **320x200** --
  `DOOM_W`/`DOOM_H` in apps/doom/components/doomplatform/doom_espix.c, the
  surface it is created at, and the engine's own "DOOM screen size: w x h: 320 x
  200" on startup. The canvas under it is whatever the display is set to, and the
  scaler stretches the game to fill that. It is 320x240 in every measurement in
  this file. A 320x200 canvas would be 17% fewer pixels than 320x240, but the
  pixels are not the point: 320x200 is the aspect the original squeezed into
  non-square pixels, and scaling it to 320x240 is what corrects it. Worth doing
  only if the viewer then scales to fit with the aspect kept.

### A PIE memcpy is not this lever

There is no bulk copy left in the path to speed up: the encoder reads the
canvas itself, a tile at a time.

## H.264, and what would reopen it

The player reads MJPEG because the JPEG codec is the only *hardware* video
decoder any target has, and that has not changed. But it is no longer the only
video decoder: `espressif/esp_h264` ships a software decoder for the S31 and the
S3 as well as the P4, and its S31 build has an assembly path the portable C build
does not. So "MJPEG, because nothing else decodes" now deserves a number rather
than an inheritance, and the number leaves the choice where it is. Three reasons,
ordered by how hard each would be to remove.

**The profile ceiling is Baseline, and nothing above it decodes.** The decoder is
tinyH264's h264bsd. It accepts `profile_idc == 66` and errors on every other
value -- read out of the shipped library rather than the README:
`h264bsdDecodeSeqParamSet` loads 66 and branches to an error path on anything
else. That is constrained baseline: CAVLC only, no CABAC, no B-slices. A default
x264 encode is High profile with CABAC, so a "standard" H.264 file does not
decode at all. Removing the ceiling means a CABAC arithmetic decoder and the
B-slice paths, against a prebuilt library whose C source the component does not
ship -- and CABAC is inherently serial, so it decodes *slower* per bit than the
CAVLC it would replace. Wrong direction for a trade that has to be won on speed.

**The decode is not the bottleneck here.** The S31's assembly decoder measures
**15.4 fps at 640x480** and 5.6 at 1280x720 single-task, 16.9 and 6.4 dual-task
-- against 5-6 ms a frame for the JPEG codec at 640x480. So H.264 in software is
an order of magnitude behind the path already in use. But the MJPEG player is not
decode-bound either: it holds 24 fps and the client sees ~8 updates a second,
because the RFB server costs ~58 ms an update at full size. A slower decoder
would not move that number; it would move the small-window case, where the
encoder is not the limit.

**The conversion is free, and that part is new.** PPA SRM takes YUV420 as an
input color mode -- `PPA_SRM_COLOR_MODE_YUV420` -- and the CSC table in the
driver binary lists `DMA2D_CSC_RX_YUV420_TO_RGB565_601` and `_709`. The decoder's
I420 output goes to PPA and comes back RGB565 in one transaction, scaled to the
canvas: no CPU conversion, and no change to the canvas format. The driver's own
error strings name the constraint ("YUV420 input does not support odd
h/w/offset_x/offset_y"), which any H.264 frame satisfies, being macroblock
aligned. RGB888 would not be easier -- the same conversion in the same engine --
and it costs 1.44 MB against 960 KiB for an 800x600 canvas, twice over. This is
the pipeline "A PIE memcpy is not this lever" anticipated: per-frame work that is
a bulk conversion and copy. PPA turns out to be the answer to it, so the PIE work
stays unnecessary.

So the deferral is one thing, and it is not the display path: the decoder cannot
read a file anyone else produced. If esp_h264 ever grows CABAC and High profile
in its assembly libraries -- the only change on the horizon that would matter --
the path is already laid: decode to I420, hand it to PPA SRM, present. Until then
a video on this display means MJPEG, and its limits are the ones listed above.

