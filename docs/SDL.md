# SDL2 on espix

SDL2 is the first compatibility layer here for other people's software rather
than espix's own: an upstream release, unpatched except for four lines that name
the platform, built as a shared library every SDL app maps. [USER-MODE.md](USER-MODE.md)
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

The tree is upstream's. Five hunks are patched in, because SDL chooses a
platform by name and there is no place outside the tree to say so: the config
chain in `SDL_config.h`, the platform string in `SDL.c`, dynapi's dlopen list,
and the video and audio bootstrap tables. They are candidates to send
upstream.

Everything else is ours and is compiled against the tree:

- `user/sdl2/SDL_config_espix.h` -- what picolibc and libespix have. Every name
  in it is in `user/libc.exports.esp32s31`, the list the S31's loader binds an
  app against.
- `user/sdl2/*.c` -- the espix video and audio backends.
- `user/sdl2/libSDL2.exports.esp32s31` -- the names an app may bind to, checked
  on every build as libc.so's and liblvgl.so's are.

## What it costs

On the S31: 756,119 bytes of code, 781,692 staged, 2,028 exported names. The
shared library is the point -- `/lib/liblvgl.so.9` is 811 KB for the same
reason -- and the S31's loader maps it once for every app that needs it.

## What a window costs

A windowed SDL app has two buffers of its content's size: the one SDL draws
into (`espix_gfx_surface`) and the window's, which the desktop composites. A
maximized 1280x800 window is about 3.8 MB of PSRAM on top of the desktop's
~7 MB, and once the libraries' page cache is warm the S31 can fail to find two
blocks that size: the resize is refused, the window keeps its size, and
`dmesg` says `no room for a 1278x740 window`. A smaller window, or a
full-screen app at its own resolution, fits. The roadmap's lend-the-buffer
work -- the window's own buffer mapped into the app -- is what removes the
second.

## What works today

The video backend is the espix one (`user/sdl2/SDL_espixvideo.c`): a window or
the screen over `espix_gfx`, the software renderer, and keys, pointer, wheel,
resize, focus and close as SDL events. A test app used while porting it ran both
ways on the S31 -- 48 squares, a scaled and rotated texture, a line -- at 43-61
frames a second at 640x480 full screen, 38-40 at 800x600, and 80-109 in a 400x300
window, over VNC.

Threads (pthreads), timers, the filesystem, signals and the dynapi table are
SDL's own.

Sound effects and music that an app asks SDL_mixer for (`Mix_*`) come from a
second shared object, `libSDL2_mixer.so.2`, built beside SDL2 by
`tools/fetch-sdl2mixer.py` and `tools/build-sdl2mixer-so.sh` (2.8.1, 181 KB of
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
coreboard's ES8311: `sdl2test --tone` plays a 440 Hz square wave through it,
and `--audio-only` does it without a window.

Thread priorities are real too: `pthread_getschedparam()` and
`pthread_setschedparam()` over two syscalls, `THREAD_SETPRIO` and
`THREAD_GETPRIO`, in the band app processes run in (1..10), with
`sched_get_priority_min/max`. SDL's audio thread asks for `TIME_CRITICAL` and
gets 10, above the process's own 3; the engine's mixer is at 20 on core 1.

## The video backend

SDL's model is a window with a framebuffer and a queue of events; espix's is
`espix_gfx`: a window (or the screen), a surface, and a present. The backend is
a translation:

- `SDL_CreateWindow` is `espix_gfx_open_window()`; `SDL_WINDOW_FULLSCREEN` is
  `ESPIX_GFX_FULLSCREEN`, which is `espix_gfx_open_mode()` -- the app's claim on
  a canvas size. `SDL_WINDOW_FULLSCREEN_DESKTOP` passes 0,0 and takes whatever
  the display has.
- The framebuffer is an `espix_gfx_surface` the app owns, and a present is
  `espix_gfx_present_surface_rect()` for each damaged rectangle. It is not the
  window's own buffer, deliberately: SDL draws whenever it likes and presents
  when a frame is done, and holding the window's lock across a frame would keep
  the desktop from compositing it.
- A key arrives as an X11 keysym, as RFB delivers it; the table in the backend
  turns it into a scancode (SDL derives the keycode and the text) and the
  printable range into UTF-8. The pointer is absolute from a viewer and a delta
  from a local mouse, and RFB's buttons 4 and 5 are the wheel.
- The close button is `SDL_WINDOWEVENT_CLOSE`; a resize or a maximise is
  `SDL_WINDOWEVENT_RESIZED` then `SIZE_CHANGED`, which makes SDL ask for a new
  framebuffer at the content's new size. An app draws at the renderer's current
  output size (`SDL_GetRendererOutputSize`), not the size it opened at.
- Fullscreen is a transition, not a flag: SDL masks `SDL_WINDOW_FULLSCREEN` out
  of the window flags until `SDL_UpdateFullscreenMode()` runs, so the driver's
  `SetWindowFullscreen` closes the window and opens the screen -- which is why a
  full-screen app is a claim on the canvas and a windowed one is a window.

The test app used while porting it is not in the tree: the SDL library is the
part that ships, and no app links it yet. From a
shell an app claims the screen over the running desktop and the desktop is
restored when it closes -- the display service remembers the previous owner
([DISPLAY.md](DISPLAY.md)).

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
- **The S3.** Without an MMU a library's writable data is every process's, and
  SDL2 has ~23 KB of globals with no per-process handle. LVGL's `lv_global_t`
  is one (`user/lvgl`); SDL2's is not, so it would need a refactor of SDL
  itself. `tools/build-sdl2-so.sh` refuses the S3 rather than ship that.

## Next

1. A full-screen request the app makes itself: a WM op that stops the desktop
   for a window that asks for the screen, so `SDL_WINDOW_FULLSCREEN` does not
   need `X-Espix-StopDesktop` in the entry.
2. `testsprite2` from SDL's own tests. The doomgeneric SDL backend was tried
   against the native port and parked: it ran visibly slower and, with no
   SDL2_mixer built, silent. The native port is the app that ships.
