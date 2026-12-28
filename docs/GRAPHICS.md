# How drawing works

A tour of what happens between an app that wants to draw something and the picture on
your screen, and of the hardware that helps. No graphics knowledge needed.
[DISPLAY.md](DISPLAY.md) has the details of the desktop and VNC.

- [Pixels and surfaces](#pixels-and-surfaces)
- [A frame's way to your screen](#a-frames-way-to-your-screen)
- [What an app asks for](#what-an-app-asks-for)
- [Who draws it](#who-draws-it)
- [The hardware that helps](#the-hardware-that-helps)
- [Why a list](#why-a-list)
- [Without that hardware](#without-that-hardware)
- [In frames a second](#in-frames-a-second)
- [What keeps it right](#what-keeps-it-right)
- [Look at it yourself](#look-at-it-yourself)

## Pixels and surfaces

A picture is a grid of dots, **pixels**, and in memory it is their colours, one after
the other, row by row. A **surface** is such a piece of memory: so many pixels wide, so
many high. To draw is to change those numbers.

How a colour is written down is the **format**:

| Format | Bytes a pixel | Good for |
|---|---|---|
| RGB565 | 2 | the screen and windows: 65,536 colours, half the memory |
| XRGB8888 | 4 | an app that works in 16 million colours |
| ARGB8888 | 4 | the same with **alpha**, how solid each pixel is: icons, soft edges |
| A8 | 1 | only the alpha: letters, which get their colour when they are drawn |
| INDEX8 | 1 | a number in a table of 256 colours: Doom, Quake and most games of their time |

An 800x600 screen in RGB565 is 960 KB. That is far more than the chip's own fast memory,
so surfaces are in **PSRAM**, a larger and slower memory beside it. Most of what follows
is about touching PSRAM as little as possible.

## A frame's way to your screen

![An app gives a list of jobs to espix_draw. The processor draws short lists, and the kernel hands long ones to the 2D-DMA and the PPA. The pixels land in a surface. The desktop puts the surfaces of windows on the canvas, and an app with the whole screen goes there directly. VNC sends the canvas to your computer; a screen on the board is planned.](images/gfx-path.svg)

1. The app says what it wants drawn, as a list of jobs, and which surface to draw on.
2. `espix_draw()` picks who draws: the processor, there in the app, or the hardware, by a
   call into the kernel.
3. The pixels go from the surface to the **canvas**, the picture of the whole screen. For an
   app in a window the desktop does that: it copies each window's surface, the lowest window
   first. An app that has the whole screen, full screen or on a board with no desktop running,
   goes there directly, made larger or smaller to fit.
4. VNC looks at what changed on the canvas, packs that, and sends it to the viewer on your
   computer. What did not change is not sent.

The canvas has one owner at a time: the desktop, an app, or the console, which shows a text
screen when nobody else is there. When an owner leaves, the one before it is back.

VNC is the only way out of the canvas today. It was made so that others can stand beside it: a
driver for a screen that is connected to the board would read the same canvas
([ROADMAP](ROADMAP.md#hardware)). Apps would not notice.

## What an app asks for

There are three kinds of job:

- **Fill** a rectangle with a colour, which may be see-through.
- **Copy** a rectangle from another surface. It can be made larger or smaller on the way,
  mirrored, or turned by a quarter.
- **Blend** a rectangle from another surface over what is there: where its alpha is low, what
  is under it shines through.

```c
#include "espix_draw.h"
#include "espix_gfx.h"

espix_pic_t screen = espix_gfx_surface_pic(window_surface);
espix_pic_t ball   = espix_gfx_surface_pic(ball_surface);

espix_draw_t jobs[] = {
    { .op = ESPIX_DRAW_FILL,  .alpha = 255, .color = 0xFF203040, .to = { 0, 0, 640, 480 } },
    { .op = ESPIX_DRAW_BLEND, .alpha = 255, .src = &ball, .to = { 100, 80, 48, 48 }, .from = { 0, 0, 48, 48 } },
};
espix_draw(&screen, jobs, 2);
```

Most apps never write this. SDL's renderer makes these lists by itself
([SDL.md](SDL.md#the-renderer)), so a game that was written for Linux gets the hardware
without knowing of it.

## Who draws it

`espix_draw()` adds up two times for a list: what the processor would need, and what the
hardware would. It gives the list to the quicker one. In numbers, measured on an S31:

| | Processor | Hardware |
|---|---|---|
| to get going | nothing | 75 µs a list, 3 µs a job |
| to fill 1,000 pixels | 19 µs | 10 µs |
| to copy 1,000 pixels | 41 µs | 13 µs |
| to blend 1,000 pixels | 185 µs | 31 µs |

So a cursor or a single letter is the processor's, and a call into the kernel would only
slow it down. A page of letters, or a window's background, is the hardware's.

The app sees no difference, and never asks which chip it is on. The same program runs on an S3,
which has none of this hardware: there the processor draws every list.

## The hardware that helps

Three blocks inside some ESP32 chips work on pixels while the processor does something else, or
sleeps:

- **2D-DMA**, a mover. Any DMA copies memory by itself; this one knows rectangles. Told a
  picture's width, it takes a block out of its middle and puts it into the middle of
  another. It does the plain copies, and it carries the pixels for the other two.
- **PPA**, the *pixel-processing accelerator*. It is two machines. The **blender** fills, mixes
  two pictures by their alpha, and changes formats, a table of 256 colours included. The
  **scaler** changes the size, mirrors, and turns by 90, 180 and 270 degrees.
- **The JPEG codec**, which packs and unpacks photographs and video frames.

None of them can draw a slanted line, turn by 37 degrees, or write text. Those are the
processor's: a letter is drawn once, into an A8 surface, and blended from there ever after.

| Chip | These blocks | In espix |
|---|---|---|
| ESP32-S31 | all three | used, and what the numbers here are from |
| ESP32-P4 | all three | planned, with the rest of espix for the P4 ([ROADMAP](ROADMAP.md#hardware)) |
| ESP32-S3 | none | the processor draws |

The drawing code asks what a chip has, not which chip it is, and already compiles for the P4. It has
not run on one: a P4 has a faster processor and one more cache, so the costs above have to be
measured again there.

## Why a list

Starting the hardware and hearing that it is done takes longer than a small job itself.
Handing over jobs one by one would waste most of its time:

![Four jobs one at a time, each with a start and an end, against four jobs in a chain with one start and one end.](images/gfx-chain.svg)

For each job the hardware reads a short note in memory: from where, to where, how large. A
note can also say where the next note is. With a list in hand, the kernel sorts it into such
**chains**, one for each run of jobs that use the same machine in the same way, and the
hardware walks each of them alone.

This is also why the choice between processor and hardware is made for the whole list: a
job too small to be worth the trip alone comes along for almost nothing.

## Without that hardware

On an S3 the processor does it all, so the trick is to be kind to PSRAM. Between it and the processor
sits the **cache**, a small, fast copy of what was used last.

A window is often drawn in layers: a background, a panel over it, letters over that. Drawn one
after the other, each layer goes out to slow PSRAM and is fetched again for the next. So a list
with layers is drawn in **bands**, a few rows at a time: all the jobs on the first rows, then all of
them on the next. The layers meet in the cache, and each pixel goes to PSRAM once.

That needs the whole list to be known in advance, too.

## In frames a second

What a game makes of it, measured on both boards:

| | S31 | S3 |
|---|---|---|
| Doom | **59** | **39** |
| Doom, while somebody watches over VNC | 52 | 37 |
| SDL: 300 tiles and 60 sprites, 640x480 | 47 | |
| SDL: a picture under four see-through panels, 640x480 | 52 | |

Doom draws 320x200 in 256 colours. espix looks the colours up and stretches the picture to
320x240, on the S31 in hardware. (`-timedemo demo1 -nosound`, 300 frames, no desktop.) SDL is for
the S31 only, and [SDL.md](SDL.md#the-renderer) has more of its numbers.

These are the frames that the game draws. A viewer sees fewer, as each has to be packed and sent:
of Doom's about 31 a second from the S3 by WiFi, and from the S31 by cable 35, or 47 to 50 when it
takes JPEG, which the S31 packs in hardware ([DISPLAY.md](DISPLAY.md#vnc-encodings-and-clients)).

## What keeps it right

- **The cache and the hardware look at different memory.** What the processor wrote may still be
  in the cache only, where the hardware does not see it. Before a list starts, the kernel writes
  the rows concerned out to PSRAM, and drops them from the cache, so that the processor reads the
  new pixels afterwards.
- **Order.** Jobs are drawn as if one after the other. A blend reads what is under it, and the
  hardware reads ahead, so where one blend lies on another the chain is cut in two between them.
- **One at a time, and in turn.** The desktop, the apps and the JPEG codec share the hardware
  through one lock. A turn is limited to two million pixels, about 60 ms, and who draws list after
  list stands behind the others each time.
- **Apps that end.** The kernel keeps a surface until no job uses it, even if its app is killed in
  the middle of one.
- **When it goes wrong.** A chain that does not end within 250 ms is stopped, the processor draws
  those jobs, and `display status` says so.

## Look at it yourself

| Command | |
|---|---|
| `display bench` | each operation by the processor and by the hardware, in millions of pixels a second |
| `strace <app>` | each list that goes into the kernel, as `gfx_draw(surface, list, jobs)` |
| `display status` | the canvas, and whether the hardware ever left something undone |

And in the source, all in [components/espix_display](../components/espix_display):

| File | |
|---|---|
| `include/espix_draw.h` | the list: what an app and the kernel both use |
| `draw.c` | who draws: the costs above |
| `draw_soft.c` | the processor's side, bands included |
| `draw_hw.c` | the chains, and the hardware |
| `canvas.c`, `rfb.c` | the screen, and VNC |
