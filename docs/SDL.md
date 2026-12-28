# SDL2 on espix

SDL2 is the first compatibility layer here for other people's software rather
than espix's own: an upstream release with four small patches that name the
platform, built as a shared library every SDL app maps. [USER-MODE.md](USER-MODE.md)
is the app environment it runs in and [apps/README.md](../apps/README.md) the app
side.

    tools/fetch-sdl2.py                 upstream 2.32.10 -> external/sdl2 (gitignored)
    tools/build-sdl2-so.sh esp32s31     -> build-sdl2-esp32s31/libSDL2.so
    /lib/libSDL2.so.2                   what an app links; tools/build-apps.sh stages it

An app adds `include(${ESPIX_ROOT}/cmake/espix-sdl2.cmake)` and calls
`espix_sdl2(<target>)`, then includes upstream's headers and calls SDL as on any
other platform. The library's SONAME is `libSDL2.so.<major>`, and an app's
`DT_NEEDED` names it, as on Linux.

## What is upstream's and what is the port's

The tree is upstream's. Eight hunks are patched in, because SDL chooses a
platform by name and there is no place outside the tree to say so: the config
chain in `SDL_config.h`, the platform string in `SDL.c`, dynapi off in
`SDL_dynapi.h` (an app's `dlopen()` is a stub, so there is nothing to swap
in), and the video, audio and render driver tables. They are candidates to send
upstream.

Everything else is ours and is compiled against the tree:

- `user/sdl2/SDL_config_espix.h` -- what picolibc and libespix have. Every name
  in it is in `user/libc.exports.esp32s31`, the list the S31's loader binds an
  app against.
- `user/sdl2/*.c` -- the espix video and audio backends, and the renderer.
- `user/sdl2/libSDL2.exports.esp32s31` -- the names an app may bind to, checked
  on every build as libc.so's and liblvgl.so's are.

## What it costs

On the S31: 621,138 bytes of code, 638,168 staged, and 836 exported names --
SDL's public API and nothing else, since it is built with `-fvisibility=hidden`
as upstream builds it. The shared library is the point -- `/lib/liblvgl.so.9`
is 811 KB for the same reason -- and the S31's loader maps it once for every
app that needs it.

## What a window costs

A windowed SDL app has one buffer of its content's size: the surface SDL draws
into, which the backend attaches to the window (`espix_gfx_attach()`) and the
desktop composites directly -- the window has none of its own, and a present
copies nothing. A maximized 1280x800 window is about 1.9 MB of PSRAM. SDL draws
into that one buffer whenever it likes, so a recomposite in the middle of a
frame, during a drag, can show it torn. A full-screen app gets a surface the
size it asked for, scaled to the canvas on present by the PPA.

## What works today

The video backend is the espix one (`user/sdl2/SDL_espixvideo.c`): a window or
the screen over `espix_gfx`, [the renderer](#the-renderer), and keys, pointer, wheel,
resize, focus and close as SDL events. A test app used while porting it ran both
ways on the S31 -- 48 squares, a scaled and rotated texture, a line -- at 43-61
frames a second at 640x480 full screen, 38-40 at 800x600, and 80-109 in a 400x300
window, over VNC.

Threads (pthreads), timers, the filesystem and signals are SDL's own.

Sound effects and music that an app asks SDL_mixer for (`Mix_*`) come from a
second shared object, `libSDL2_mixer.so.2`, built beside SDL2 by
`tools/fetch-sdl2mixer.py` and `tools/build-sdl2mixer-so.sh` (2.8.1, 177 KB of
code) and linked with `espix_sdl2_mixer(<target>)` from
`cmake/espix-sdl2.cmake`. Its vendored decoders are the ones built -- WAV,
FLAC (dr_flac), MP3 (minimp3), OGG (stb_vorbis) -- so it needs no system codec;
the codecs it could load from the system and its MIDI synth are not built.
MIDI-only music is therefore silent, as it is in the native Doom. A tone
through `Mix_QuickLoad_RAW` plays on the ES8311.

`libSDL2_net.so.2` is the third: SDL's TCP and UDP sockets (`SDLNet_*`), 7 KB of
code, built by `tools/fetch-sdl2net.py` and `tools/build-sdl2net-so.sh` and
linked with `espix_sdl2_net(<target>)`. Its one patch is the reverse resolver
`SDLNet_ResolveIP` asks for and espix does not have: it returns the numeric
address.

Audio is the espix driver (`user/sdl2/SDL_espixaudio.c`) on
`espix_audio_stream`: one output device, 16-bit stereo at 44.1 kHz (the engine
adopts the format if the sink can, or converts; SDL converts the app's), and
`PlayDevice` writes the mix buffer and blocks while the engine's ring is full.
That block is the clock -- the engine drains to the sink on its own task, so
the app paces itself to it and does not drift. On the S31 the sink is the
coreboard's ES8311.

Thread priorities are real too: `pthread_getschedparam()` and
`pthread_setschedparam()` over `THREAD_SETPRIO` and `THREAD_GETPRIO`, with
`sched_get_priority_min/max` naming the band app processes run in (1..10). As on
Linux, a thread may lower its priority and only root may raise it above the
process's own 3. SDL's audio thread asks for `TIME_CRITICAL`; as a user it stays
at 3, which the engine's ring (about 185 ms) covers, and the engine's mixer is
at 20 on core 1.

## The renderer

`user/sdl2/SDL_render_espix.c` is the renderer an app gets from `SDL_CreateRenderer()`. It is SDL's
own software renderer with one thing added: a frame's drawing is gathered into one list for
`espix_draw()`, which picks the processor or the chip's drawing hardware
([GRAPHICS.md](GRAPHICS.md)): the S31's today, the P4's once espix runs there.

| In the list | By the software renderer, in its place in the frame |
|---|---|
| clears and filled rectangles, see-through too | points, slanted lines, triangles (`SDL_RenderGeometry`) |
| horizontal and vertical lines, outlines | |
| texture copies, plain, blended, faded with an alpha | copies with a colour mod, or with the `ADD`, `MOD` and `MUL` blend modes |
| flips and turns by 90, 180 and 270 degrees | turns by any other angle |
| scaled copies | scaled copies that are cut off by the clip or the window's edge |

On the S31, 640x480, milliseconds to draw a frame, and frames a second with its present:

| | SDL's software renderer | espix's |
|---|---|---|
| 300 tiles and 60 sprites | 50 ms, 18.7 fps | **17 ms, 47 fps** |
| an ARGB8888 picture under four see-through panels | 48 ms, 19 fps | **15 ms, 52 fps** |
| some of everything, scaling, flips and turns included | 121 ms, 8 fps | **19 ms, 43 fps** |

- **Textures in RGB565, ARGB8888 and RGB888** are espix surfaces, which the hardware can reach.
  Any other format works, by the software renderer.
- **A scaled copy is smooth** when the hardware does it. An app that wants hard pixels says so, with
  `SDL_SetTextureScaleMode(texture, SDL_ScaleModeNearest)` or the hint
  `SDL_RENDER_SCALE_QUALITY=nearest`, and gets them from the processor. A scaled *blend* is the
  processor's too.
- **Pixels differ by one or two steps** of RGB565 in blends, as the two round differently.
- `SDL_RENDER_DRIVER=software` in the environment names SDL's own renderer, to compare.

## The video backend

SDL's model is a window with a framebuffer and a queue of events; espix's is
`espix_gfx`: a window (or the screen), a surface, and a present. The backend is
a translation:

- `SDL_CreateWindow` is `espix_gfx_open_window()`; `SDL_WINDOW_FULLSCREEN` is
  `ESPIX_GFX_FULLSCREEN`, which is `espix_gfx_open_mode()` -- the app's claim on
  a canvas size. `SDL_WINDOW_FULLSCREEN_DESKTOP` passes 0,0 and takes whatever
  the display has.
- The framebuffer is an `espix_gfx_surface` the app owns, and a present is
  `espix_gfx_attach()` with each damaged rectangle: the window shows the app's
  surface, as a Wayland compositor shows a client's buffer, and the kernel holds
  a reference so the desktop can composite it whenever it needs to.
- A key arrives as an X11 keysym, as RFB delivers it; the table in the backend
  turns it into a scancode (SDL derives the keycode and the text) and the
  printable range into UTF-8. The pointer is absolute from a viewer and a delta
  from a local mouse, and RFB's buttons 4 and 5 are the wheel.
- `SDL_WaitEvent()` sleeps in `poll()` on every window's event descriptor and a
  pipe that `SDL_PushEvent()` writes to, so an app that waits uses no processor.
- The close button is `SDL_WINDOWEVENT_CLOSE`; a resize or a maximise is
  `SDL_WINDOWEVENT_RESIZED` then `SIZE_CHANGED`, which makes SDL ask for a new
  framebuffer at the content's new size, and the backend attaches that. An app draws at the renderer's current
  output size (`SDL_GetRendererOutputSize`), not the size it opened at.
- Fullscreen is a transition, not a flag: SDL masks `SDL_WINDOW_FULLSCREEN` out
  of the window flags until `SDL_UpdateFullscreenMode()` runs, so the driver's
  `SetWindowFullscreen` closes the window and opens the screen -- which is why a
  full-screen app is a claim on the canvas and a windowed one is a window.

No app in the tree links SDL, so the default build neither fetches nor builds
it; an SDL app carries a `manual` marker, as `apps/lvgl-demo` does, so it stays
out of the default build too. From a shell an app claims the screen over the
running desktop and the desktop is restored when it closes -- the display
service remembers the previous owner ([DISPLAY.md](DISPLAY.md)).

## Making an SDL app fast here

SDL itself costs little; what an app asks of it can cost a lot. Doom's engine on the S31,
full screen, `-timedemo demo1 -nosound`, 300 frames, with SDL's own renderer and with espix's:

| front end | SDL's renderer | espix's |
|---|---|---|
| the native port, not SDL: a surface of 256 colours, converted and scaled by the PPA | | **58.3 fps** |
| SDL: its palette to 565 by the app, into `SDL_GetWindowSurface()` | | 44.0 fps |
| SDL: a 565 streaming texture the window's size, `SDL_RenderCopy()` | 34.1 fps | **39.8 fps** |
| doomgeneric's SDL backend as shipped: 640x400, 32-bit, an `RGB888` texture | 3.7 fps | **9.6 fps** |

- Draw at the size the game renders and let the present scale it: the hardware does that.
- Draw in 565 (`SDL_PIXELFORMAT_RGB565`, the window surface's format). 32-bit pixels are twice the
  memory to go through, and in Doom most of what is left is the engine writing them.
- A game with a palette of its own does best with an espix surface of 256 colours (`ESPIX_FMT_INDEX8`,
  [GRAPHICS.md](GRAPHICS.md)), as the native port has: SDL2's renderer has no such textures.
- Let the renderer draw: a texture that is copied, blended or scaled is the hardware's work, where
  pixels that the app mixes itself are the processor's.
- In an app with much arithmetic keep to `float`: the S31 computes it in hardware, and `double` in
  software. One `x * 0.1` makes a double; `-fsingle-precision-constant` makes those `float` too.

## Two things espix had to fix

**64-bit division.** gcc emits `__udivdi3` for a 64-bit divide, and libgcc
answers it with `__udivmoddi4` -- which both the toolchain's libgcc and
esp-clang's compiler-rt build with absolute relocations, so
`tools/build-libc.sh` dropped them and the link left the symbol undefined.
`user/libgcc/divdi3.c` is one PIC implementation, in `libgcc-pic.a`, so every
shared object that divides a 64-bit value carries it. SDL's blitters and its
64-bit integer printing were the first to need it.

**`u_int32_t`.** On rv32 gcc defines `__UINT32_TYPE__` as `long unsigned int`,
so `uint32_t` is `unsigned long`, and picolibc's `u_int32_t` follows it. SDL's
`src/libm` copies of fdlibm typedef `u_int32_t` as `unsigned int`, which is a
different type even though it is the same size -- a typedef redefinition, not
an ABI difference. The fix is not to build them: picolibc has the math
functions, and SDL's own fdlibm is only for a libc that does not. A port that
does need its own copy adds `__ESPIX__` to the guard, as SDL already does for
Haiku, the PSP, the 3DS and the PS2.

## What is not there

- **OpenGL, Vulkan, EGL.** No GPU interface to bind to.
- **Joystick, gamepad, haptic, sensor.** Nothing to open until espix has a USB
  HID gamepad driver.
- **Clipboard.** espix has none yet ([ROADMAP.md](ROADMAP.md)).
- **`SDL_LoadObject`.** `dlopen()` inside an app is a stub by design
  ([ROADMAP.md](ROADMAP.md) has the loader it would need).
- **MIDI music.** SDL_mixer's MIDI needs a synth -- FluidSynth or TiMidity with
  a soundfont or GUS patches, or a native MIDI device -- and espix has none;
  the native Doom's music is a stub too. `esp_midi` is an IDF component, not an
  SDL_mixer plugin, and its SF2 is over 1 MB, so it waits for a rootfs that can
  carry it. The Linux-like shape would be a kernel MIDI service (a synth plus a
  raw-MIDI API) with a `Mix_MusicInterface` on top; for Doom alone an OPL
  emulator with the WAD's GENMIDI is the small route, with no soundfont.
- **The S3.** Without an MMU, and with no FDPIC in Espressif's Xtensa GCC, a
  library loaded once has one set of globals for every process. libc is split
  for that, and LVGL keeps its state in `lv_global_t`; SDL2 keeps ~23 KB of
  state in plain globals, so one copy cannot be shared between apps. A copy
  loaded per process would work but share nothing, so `tools/build-sdl2-so.sh`
  refuses the S3 until a library can be shared there.

## Next

1. A full-screen request the app makes itself: a WM op that stops the desktop
   for a window that asks for the screen, so `SDL_WINDOW_FULLSCREEN` does not
   need `X-Espix-StopDesktop` in the entry.
2. `testsprite2` from SDL's own tests.
