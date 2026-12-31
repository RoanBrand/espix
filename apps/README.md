# espix example apps

Each directory here is a standalone project, not part of the espix firmware. Each
builds to an ELF that the device loads at runtime. Most are ordinary POSIX
programs built with `tools/espix-cc`; `neopixel` is an ESP-IDF project, and the
worked example for building an app that way.

| app | shows |
|---|---|
| [hello](hello/) | the minimum: a C app, argv, an exit status |
| [basic](basic/) | an interactive native BASIC terminal and `.bas` file interpreter, derived from mpBASIC; optional |
| [plasma](plasma/) | the graphics/input ABI: a full-screen app the desktop launches from an icon |
| [doom](doom/) | a large C program from upstream, with sound, input and a video mode of its own |
| [mosquitto](mosquitto/) | a real server as an app: the Eclipse Mosquitto MQTT broker, built from upstream with a small platform seam and no patches |
| [tailscale](tailscale/) | the board in your Tailscale network: a daemon and its command, a network interface of its own over `/dev/net/tun`, root given up at the start |
| [lvgl-demo](lvgl-demo/) | LVGL in an app, linked in or from `/lib/liblvgl.so.9`: LVGL's widgets demo and benchmark; the template for an LVGL app |
| [c3mini](c3mini/) | a third-party LVGL UI from source: fbiego's esp32-c3-mini watch (MIT, a SquareLine export), unchanged over espix's board layer; built only when named |
| [musl](musl/) | another libc: official musl for static programs on the S31, and its tests for either libc; built only when named |
| [micropython](micropython/) | Python 3 scripts and a prompt: MicroPython's Unix port, unpatched; optional, built when named |
| [tinygo](tinygo/) | programs in Go, compiled on your computer with TinyGo, for the S31; optional, built when named |
| [sqlite](sqlite/) | SQLite's shell, upstream's source unchanged, with several processes on one database; optional, built when named |
| [htop](htop/) | a full-screen terminal program from upstream: htop over ncurses, both autotools projects, built by the app's own `build.sh` |
| [neopixel](neopixel/) | an Arduino sketch and a real Arduino library, as an ESP-IDF project |

The firmware build builds and stages these for you: `idf.py build` runs
`tools/build-apps.sh`, which drops each one into `fsroot/bin/` so
`make flash-fs` carries it. Skip it with `idf.py -DESPIX_BUILD_APPS=OFF build`.
An app with a `manual` file (the LVGL apps, lvgl-demo and c3mini, which cost
flash) is left out of that and of a release: `tools/build-apps.sh lvgl-demo`
builds it into `apps/lvgl-demo/build-<target>/`, and copying it over is yours.
The staged binaries are build artifacts and are not committed; the sources here
are.

## POSIX apps

A POSIX app is C against standard headers, with nothing espix-specific in its
build. `tools/espix-cc` is its compiler, as `musl-gcc` is for musl, and
`cmake/espix-uapp.cmake` makes it a CMake project's:

```bash
cmake -S apps/hello -B apps/hello/build -DCMAKE_TOOLCHAIN_FILE=cmake/espix-uapp.cmake -DESPIX_TARGET=esp32s3
cmake --build apps/hello/build
tools/espix-cc --strip apps/hello/build/hello hello.staged
scp hello.staged esp@<host>:hello
ssh esp@<host> ./hello
```

`sudo mv hello /bin/` on the board makes it a command.

The same source builds for both chips. On the S31 it is a U-mode executable that
needs `/lib/libc.so`, bound by name when it starts, as on Linux. On the S3 it is a
shared object the kernel relocates, carrying libc's state (getopt, the
environment, stdio, atexit) and sharing libc's code in `/lib/libc.so`. `-static`
links all of libc into the app instead. docs/USER-MODE.md has the details.

espix's own calls (graphics, audio, `espix_proc.h`) are headers in
`components/*/include`; `apps/plasma/CMakeLists.txt` shows the include lines.

## IDF-project apps

An app that needs ESP-IDF components, such as Arduino's core and its libraries,
can be an IDF project instead. `neopixel` is one, and the example to copy. Its
libc is its own, as a POSIX app's is: `cmake/espix-app.cmake` links libespix and
the app's part of libc, so only IDF's drivers, FreeRTOS and the C++ runtime come
from the firmware. It runs on the S3 only (`neopixel/targets`).

`neopixel` is a normal `setup()`/`loop()` sketch with one addition: a
`teardown()`, called when someone stops the app. An Arduino sketch never needs
one, because a board runs until the power goes; an espix app is a process, and
what it switched on is its own to switch off.

The `main()` that calls all three lives in `neopixel/main/espix_sketch.{h,cpp}`
— the app's own shim, not something espix provides. Copy those two files and
`ctors.ld` beside a sketch of your own to get the same shape.

**`delay()` is a cancellation point.** The shim wraps it, so a stop request ends
the app inside whichever `delay()` is running: `teardown()` runs and that
`delay()` never returns. Worth knowing, because it is the one place the sketch
does not show you what is happening — a `delay(5000)` interrupted after 127ms
looks like nothing until you know. A `loop()` that never delays is still
stopped, checked between iterations.

The sketch departs from stock Arduino in three places, each commented where it
appears: the NeoPixel object is a pointer built in `setup()` (see the note on
global constructors below), output is `printf` rather than `Serial` — espix
gives each app a stdout belonging to whoever ran it, where `Serial` would write
to the physical UART and be invisible over SSH — and delays are multiples of
10ms, because espix runs a 100Hz tick and Arduino's `delay()` truncates.

To build one by hand:

```bash
cd apps/neopixel
idf.py -G 'Unix Makefiles' set-target esp32s3   # once; enables `idf.py elf`
idf.py elf
scp build/neopixel.app.elf esp@<host>:neopixel
```

### What an IDF-project app may call

Its own code, the IDF and Arduino components it links, its libc (libespix,
libc's per-app part, and `/lib/libc.so`), and what the firmware publishes:
`espix_proc/abi_drivers.c` for peripherals, FreeRTOS and IDF's heap and logging,
`abi_cxx.cpp` for the C++ runtime, `abi_alloc.c` and `abi_pthread.c` for memory
and threads, and `abi_gfx.c` and `abi_audio.c`
for the screen and sound. The firmware publishes no Arduino API: a sketch gets
Arduino by linking the Arduino component, which is why `apps/neopixel` carries
that dependency and the firmware does not.

IDF's socket headers make `socket()` and the rest inline calls to lwIP's
`lwip_socket()` and friends. libespix answers those names too, so an IDF
project's sockets are its process's own, like its files.

Anything else fails the load with `Can't find symbol X`, on the line above
espix's own `undefined symbol`, and in `dmesg`. To see what an app needs:

```bash
xtensa-esp32s3-elf-readelf -sW build/app.app.elf | awk '$7=="UND"{print $8}' | sort -u
```

`tools/check-abi.py` reads every table on every build and fails it on an entry
that cannot be reached.

**Why the tables are hand-written.** With no MMU they are the sandbox: an app
shares the address space and is bounded by what it can name. elf_loader's
`tool/symbols.py` would generate a table from the whole firmware and publish the
WiFi driver, the flash API and espix's internals to every app, so espix leaves it
off. Adding a name is nearly free, but it should be something that cannot reach
past the caller's own memory.

### What its CMakeLists has to say

One line, after `project()`:

```cmake
include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/espix-app.cmake")
```

It links the app's libc and sets its entry point, and makes the app agree with
the kernel about `off_t`, and so about the layout of `struct stat`.
`tools/check-abi.py` fails the firmware build when a project under `apps/` does
not include it. It puts the app's libc in `ELF_LIBS`, so an app adds its own link
options to that variable (`string(APPEND ELF_LIBS " ...")`) rather than setting
it.

### Three things that will catch you

**C++ entry points need `extern "C"`.** `project_elf()` compiles with
`-Dmain=app_main`, and libespix's entry calls `app_main` as `main`. Without
`extern "C"` the name is mangled and the link fails for want of `app_main`.

**Global constructors need a linker script.** They work, but not for free. The
loader resolves an address only inside five sections it knows by name —
`.text`, `.data`, `.rodata`, `.data.rel.ro`, `.bss` — and a constructor pointer
normally lands in `.ctors`, which is not one of them. `esp_elf_map_sym()` returns
0 for it and the loader dereferences that, so the app dies during relocation,
before its first instruction.

`neopixel/ctors.ld` folds `.ctors` into `.data` and names its bounds, and the
shim walks them before `setup()`. Copy that file and the `set(ELF_LIBS ...)`
line from `neopixel/CMakeLists.txt` to get the same in another app. An app also
needs to define `__dso_handle` (see `espix_sketch.cpp`): a global with a
*destructor* registers it through `__cxa_atexit`, and `-nostdlib` never links
the `crtbegin.o` that normally supplies that symbol — without it the link fails
with the memorably unhelpful `final link failed: bad value`.

**Static link order matters.** `ELF_COMPONENTS` becomes one link line of plain
archives, resolved left to right. A library must be listed *before* the
component it draws symbols from, or those symbols are silently left undefined —
`-nostdlib -shared` produces an ELF regardless, and the failure only appears at
load.

## Stopping cleanly

`kill` asks before it deletes. A POSIX app gets `SIGTERM` and may handle it as
on Linux. An IDF-project app polls `espix_app_stopping()` to put its hardware
back — see `neopixel`, which turns the LED off rather than leaving it lit:

```c
extern "C" bool espix_app_stopping(void);

while (!espix_app_stopping()) { /* ... */ }
/* tidy up here */
```

An app that ignores it is deleted a few hundred milliseconds later.

## Graphics and input

`espix_gfx.h` is the app-facing graphics ABI: the whole screen or a window, an optional
render surface, and a queue of input events. An app claims the screen with
`espix_gfx_open()`, draws into the framebuffer from
`espix_gfx_lock()` -- or into a surface and `espix_gfx_present_surface()`,
which the PPA scales -- presents, and drains `espix_gfx_poll_event()` once a
frame. An app that draws only when something happens sleeps instead, in `poll()`
on `espix_gfx_event_fd()`, beside its sockets and timeouts
([POLLING.md](../docs/POLLING.md)). `espix_gfx_close()` gives the screen back.
`apps/plasma` is the worked example.

`espix_gfx_open_mode(w, h)` is the same claim with the app's video mode: the
canvas it wants to itself while it owns the screen. `espix_gfx_open()` is
`espix_gfx_open_mode(0, 0)` -- "leave it as it is" -- which is what an app that
draws into a small surface and lets the display scale it up wants, and plasma
passes. Doom passes `320, 240`: its own height rather than the 320x200 it
renders, because that is the size that puts Doom's non-square pixels back at
4:3. The desktop's resolution is restored when the app closes, and the mode is
never written to `/etc/display.conf`.

**Under a desktop an app can have a window instead.**
`espix_gfx_open_window(title, w, h, flags)` asks for one that opens with its
content w x h (NULL title: the program's name); where no desktop is on screen it is the screen
at that size, as `espix_gfx_open_mode(w, h)` gives, so one binary runs both
ways, and `espix_gfx_is_window()` says which it got. In a window the lock gives
the content's own buffer, not the canvas, and present tells the desktop what
changed in it. The desktop draws the frame and composites the content, as it
does a video's frames; it sends the app pointer events in content coordinates
while the pointer is over it, `ESPIX_INPUT_LEAVE` when it goes, and keys while
it has the focus, with `ESPIX_INPUT_FOCUS` as that comes and goes; and it draws
the pointer itself. Neither side waits on the other's drawing: the desktop skips a
part the app is drawing and repaints it at the next present. After it opens
the size is the user's, as on any desktop -- its edges, its corners, maximise --
and the app is sent `ESPIX_INPUT_RESIZE` with the new size, which its next lock
has; an app that reads the size from every lock, as it should, follows without
knowing more. `ESPIX_GFX_FIXED` keeps the window at the size asked for, for a UI
laid out for one size, and `espix_gfx_size_hints()` gives a minimum and a
maximum the edges and maximise keep to (`lv_espix_window_size_hints()` in
LVGL). The close button sends `ESPIX_INPUT_CLOSE`, a second
press SIGTERM, and `desktop stop` sends CLOSE to every window; a window goes
with its process. `ESPIX_GFX_FULLSCREEN` insists on the screen, as a game would.

The canvas is RGB565 and shared with the desktop and the VNC encoder, so the
lock is real: draw inside it and present promptly. A process killed while
holding it is the one case it cannot survive -- the holder's TCB is gone, and
handing a FreeRTOS mutex back walks it -- so the process layer **orphans** the
lock instead. The canvas loses mutual exclusion for the rest of the boot, which
is the price of not taking a watchdog reset.

**Ctrl+C follows the terminal the app was started from.** The app owns the
keyboard while it owns the screen or its window has the focus, so a key its
terminal would signal on --
^C, ^\ and ^Z -- goes to that terminal while `ISIG` is on there, as if typed
into it: SIGINT (SIGQUIT, SIGTSTP) to its foreground group, and a third ^C
insists. An app that clears `ISIG` with `tcsetattr`, as raw-mode programs do,
gets Ctrl+C as a key, and so does one started without a terminal, from a
desktop icon. The LVGL apps handle SIGINT by giving the screen back.

**The desktop launches apps from desktop entries**, the freedesktop.org
`.desktop` files Linux desktops read. An app ships one as
`apps/<name>/<name>.desktop`, which `tools/build-apps.sh` stages into
`/usr/share/applications`, where the start menu's Applications lists it; with a `desktop-icon`
file beside it, it goes to `~/Desktop` too and is an icon on the desktop. A
user's own go in `~/.local/share/applications` (one of the same name replaces
the system's; `Hidden=true` takes it away) and `~/Desktop`.

    [Desktop Entry]
    Type=Application
    Name=doom
    Exec=/bin/doom
    Icon=gamepad-2
    X-Espix-StopDesktop=true
    X-Espix-Color=#C0392B

`Exec` is a program on `/bin` or a path, and its arguments; `Icon` is a Lucide
name (`terminal`, `folder`, `settings`, `hard-drive`, `gamepad-2`, `sparkles`
and `app-window` are drawn at an icon's size, the rest only in the menu).
How an entry starts:

- `Terminal=true` runs the command in the desktop's terminal, as htop's does.
- By default the app starts beside the desktop, with no terminal, and opens a
  window or takes the screen as it runs, as `lvgl-demo` does.
- `X-Espix-StopDesktop=true` stops the desktop first and starts it again when
  the app ends: for a full-screen app that needs the desktop's PSRAM before it
  loads, as doom does, which sizes its zone from what is free when it starts.
  The desktop resets its pointer state on coming back, because the click that
  started the app sent its *release* to the app.

Files and `desktop open <path>` start a `.desktop` file they are given. The
reader is `components/espix_desktop/launchers.c`.

## LVGL apps

An app can draw with LVGL, its own copy linked in or the one shared library:
the desktop's LVGL is the kernel's, configured for the desktop, and is not
offered to apps. `lvgl-demo` is the template:

- `CMakeLists.txt` calls `espix_lvgl(<target> CONF_DIR <dir> [DEMOS ...])` from
  `cmake/espix-lvgl.cmake`, which compiles the LVGL tree the firmware build
  fetched (`managed_components/lvgl__lvgl`, so build the firmware once first)
  with the app's own `lv_conf.h`, at `-O2`, and links it in with espix's driver
  and only what the app uses.
- `lv_conf.h` sets only what differs from LVGL's defaults: RGB565, libc's
  allocator, LVGL's pthread layer with two drawing threads, the fonts.
- `espix_lvgl(<target> SHARED [DEMOS ...])` links `/lib/liblvgl.so.9` instead
  (`tools/build-lvgl-so.sh`), all of LVGL in one copy every such app maps. The
  app compiles with the library's `user/lvgl/lv_conf.h`, so a feature it leaves
  out fails the app's build. `-DESPIX_LVGL_SHARED=ON`, or `ESPIX_LVGL_SHARED=1`
  in the environment, makes any app shared without a change to it:
  `ESPIX_LVGL_SHARED=1 ./tools/build-apps.sh lvgl-demo`. `build-apps.sh` stages
  the library beside `libc.so` only when an app it stages links it, so a release
  carries it only then; a `manual` app copied over by hand needs it copied to
  `/lib/liblvgl.so.9` too.
- `main.c` is LVGL's usual start, over the driver in `user/lvgl/lv_espix.h`:

```c
lv_init();
lv_display_t *d = lv_espix_display_create(0, 0);   /* a window, or the screen */
lv_espix_pointer_create(d);
lv_espix_keypad_create(d);
ui_init();                                          /* a SquareLine export, say */
lv_espix_run(&stop);                                /* until a signal or the close button */
lv_deinit();                                        /* closes the window, or gives the screen back */
```

The driver asks `espix_gfx` for a window, which is the screen where no desktop
runs, and draws the same way in both. On the S31 LVGL draws straight into a
surface mapped into the app that present copies in, with the lock held while
LVGL runs so a resize never lands mid-render. On the S3, where the screen is
the canvas the VNC encoder reads, LVGL draws a 100-row band
(160 KB at 800 wide) in the app's own memory, and each band is copied in under
the lock and presented, so the encoder works while LVGL draws: a viewer of
`lvgl-demo`'s gauges gets 8.5 updates a second against 4.9 when LVGL draws in
the canvas, though LVGL's own rate falls from 34 frames a second to 25, the
copy being 16 ms of a frame. `LV_ESPIX_BAND` in the environment sets the rows,
0 drawing in the screen directly. With `LV_ESPIX_PACE=1` the driver is paced:
it keeps one frame ahead of what the display has taken (`ESPIX_INPUT_FRAME`)
and no more. It is off by default, because it measured no better: on the S31 a
window of the Analytics gauges gave a viewer 28 or 38 updates a second either
way, and on the S3 `lvgl-demo benchmark` used the same 65% of the CPU paced or
not while a viewer got 6.4 updates a second paced against 8.5 unpaced. A viewer's
pointer and keys and a local mouse arrive as LVGL input, and the wheel scrolls
what is under the pointer. The pointer is queued for LVGL's own reads, as a
polled mouse is, so a swipe adds up to a gesture: moves with the button state
unchanged are one read, and every press and release a read of its own. Once a
mouse is seen the driver draws the desktop's
arrow on the screen -- in a window the desktop draws it; a touch screen sends
none, so shows none. A window resized by the user is drawn at its new size, LVGL
laying it out again; `lv_espix_window_create(title, w, h, LV_ESPIX_FIXED)` keeps
one the size a UI was laid out for, as c3mini's watch is. The window's close
button ends `lv_espix_run()`. Handle
`SIGTERM`, `SIGINT` and `SIGHUP` by leaving the loop. A process that ends
without `lv_deinit()` still gives the screen back as it goes, but on the S3 one
killed while it copies a band in orphans the canvas lock (KNOWN-ISSUES).

`lvgl-demo [-s WxH] [-t SECONDS] [widgets|benchmark]` is built only when named
(above), 900 KB staged on the S31 with LVGL linked in and 300 KB shared, the rest
the demos' images and fonts; `lvgl-demo benchmark` prints LVGL's per-scene
numbers and quits. On the S31 the shared build averages 45 frames a second and
12-13 ms a render against 43-44 and 16 linked in. `liblvgl.so.9` is 811 KB, so
it pays from the second LVGL app. On the S3 it may not load
beside the desktop's Terminal while a viewer is connected (KNOWN-ISSUES).

### SquareLine Studio

`tools/squareline/install.sh` adds espix to SquareLine Studio's new-project
wizard as a board (`~/SquareLine/boards/espix/`), so a project made from it is
already an espix app:

1. *Create > espix*: LVGL 9.6, 16-bit colour, the window's size (up to
   1280x800).
2. Design the UI, then *Export > Create Template Project* once, and
   *Export > Export UI Files* after each change. `ui/` is SquareLine's; the
   project's `main.c`, `lv_conf.h` and `CMakeLists.txt` are its own.
3. `sh build.sh` (`sh build.sh esp32s3` for the S3), then
   `sh deploy.sh esp@<board>` or an ssh alias (`sh deploy.sh s3 esp32s3`): one
   sftp login puts the app in `~/.local/bin` and its desktop entry in
   `~/.local/share/applications`, so it is under Start > Applications.

The window keeps the project's size (`LV_ESPIX_FIXED`). Every built-in
Montserrat size is enabled; the link keeps those the UI uses. A project builds
against the checkout the board was installed from, or `ESPIX_ROOT`, whose
firmware has been built once. UI files exported for another board build too:
`compat/` answers their `#include "lvgl/lvgl.h"`.

## SDL apps

An app can use SDL2 instead of espix's own graphics API: `espix_sdl2(<target>)`
from `cmake/espix-sdl2.cmake` links `/lib/libSDL2.so.2`, which
`tools/build-sdl2-so.sh` builds from upstream SDL 2.32.10 ([SDL.md](../docs/SDL.md)).
SDL_mixer (sound effects and music) is a second library, `libSDL2_mixer.so.2`,
linked with `espix_sdl2_mixer(<target>)`; WAV, FLAC, MP3 and OGG are built in,
and MIDI is silent for now. SDL_net is a third, `espix_sdl2_net(<target>)`.
SDL2 is built for the S31 alone, so an SDL app is S31-only (`targets`), and it
carries a `manual` marker so the default build neither fetches nor builds SDL.
No app in the tree links it yet.
