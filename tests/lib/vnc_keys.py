#!/usr/bin/env python3
"""Drive the desktop over VNC, as a person at the board would.

    vnc_keys.py <host> STEP...

Each STEP, in order:
    click:X,Y           press and release the left button there
    dbl:X,Y             two clicks, as a double click
    type:TEXT           type TEXT and Enter, then wait for the command to start
    key:KEYSYM          press and release one key (0xFF52 is Up, 0xFFBE F1)
    sleep:S             wait S seconds
    drag:X,Y,DX,DY,N    drag from (X,Y) in N steps of (DX,DY), keep moving after the drop,
                        then print "drag copies=C stale=S bytes=B": the CopyRects sent, the
                        pixels where the viewer's picture differs from a fresh full frame,
                        and the median bytes per motion
    dragx:X,Y,DX,DY,N   the same, asking for a whole frame halfway through, as a viewer that
                        connects mid-drag does
    cursor              (first step only) a viewer that draws the pointer itself
    macos               (first step only) one that offers what macOS Screen Sharing does: ZRLE and the
                        pointer, no CopyRect
    jpeg:PATH           write a small test JPEG to PATH on this machine (no host needed)
    pump:S              take updates for S seconds, as a viewer does while it waits
    check               take updates until the screen is still, then print "check stale=S": the
                        pixels where the viewer's picture differs from a fresh full frame
    snap:PATH           write a full frame to PATH, as raw 32-bit pixels
    screen              print the on-screen console's text, read back through its font, one
                        "screen| " line a row
    say:TEXT            print TEXT, to tell one screen from the next in the output
    pixel:X,Y           print "pixel X,Y RRGGBB", the colour there in a fresh full frame

Coordinates come from `desktop ls`, so the steps do not know the desktop's layout.
"""

import base64
import sys
import time

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from rfb import Rfb, load_font, pixel, read_screen  # noqa: E402

TEST_JPEG = (
    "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"
)


def point(s):
    return [int(v) for v in s.split(",")]


def drag(c, x, y, dx, dy, n, full_at=0):
    c.pointer(x, y, 0)
    c.frame()
    c.pointer(x, y, 1)
    c.frame()
    copies0 = c.wire["encodings"].get(1, 0)
    sizes = []
    for i in range(1, n + 1):
        b0 = c.wire["bytes"]
        c.pointer(max(0, x + dx * i), max(0, y + dy * i), 1)
        c.frame(full=(i == full_at))
        if i != full_at:
            sizes.append(c.wire["bytes"] - b0)
        time.sleep(0.02)                # a mouse's pace: the desktop composites a drag every 16 ms
    c.pointer(max(0, x + dx * n), max(0, y + dy * n), 0)
    c.frame()
    for i in range(1, 6):
        c.pointer(max(0, x + dx * (n + i)), max(0, y + dy * (n + i)), 0)
        c.frame()
    time.sleep(0.5)
    for _ in range(4):
        c.frame()
    seen = bytes(c.fb)
    full = bytes(c.frame(full=True))
    bad = [i // 4 for i in range(0, len(seen), 4) if seen[i:i + 3] != full[i:i + 3]]
    box = ""
    if bad:
        xs = [p % c.width for p in bad]
        ys = [p // c.width for p in bad]
        box = " box=%d,%d-%d,%d" % (min(xs), min(ys), max(xs), max(ys))
    sizes.sort()
    print("drag copies=%d stale=%d bytes=%d%s" % (c.wire["encodings"].get(1, 0) - copies0, len(bad),
                                                  sizes[len(sizes) // 2], box))


def pump(c, secs):
    end = time.time() + secs
    while time.time() < end:
        c.frame()


def check(c):
    pump(c, 1.5)
    seen = bytes(c.fb)
    full = bytes(c.frame(full=True))
    stale = sum(1 for i in range(0, len(seen), 4) if seen[i:i + 3] != full[i:i + 3])
    print("check stale=%d" % stale)


def main():
    steps = sys.argv[2:]
    if steps and steps[0].startswith("jpeg:"):
        with open(steps[0][5:], "wb") as f:
            f.write(base64.b64decode("".join(TEST_JPEG)))
        return
    kinds = {"cursor": {"cursor": True},
             "macos": {"cursor": True, "copyrect": False, "hextile": False, "zrle": True, "depth": 32}}
    kind = kinds.get(steps[0] if steps else "", {})
    if kind:
        steps = steps[1:]
    c = Rfb(sys.argv[1], **kind)
    c.connect()
    c.frame(full=True)
    for step in steps:
        kind, _, arg = step.partition(":")
        if kind == "click":
            x, y = point(arg)
            c.pointer(x, y, 0)
            time.sleep(0.05)
            c.click(x, y, settle=0.5)
        elif kind == "dbl":
            x, y = point(arg)
            c.pointer(x, y, 0)
            time.sleep(0.05)
            c.click(x, y, settle=0.08)
            c.click(x, y, settle=0.8)
        elif kind == "type":
            c.type_text(arg + "\n")
            pump(c, 2.0)
        elif kind == "key":
            sym = int(arg, 0)
            c.key(sym, True)
            time.sleep(0.05)
            c.key(sym, False)
            time.sleep(0.3)
        elif kind == "sleep":
            time.sleep(float(arg))
        elif kind == "drag":
            drag(c, *point(arg))
        elif kind == "dragx":
            p = point(arg)
            drag(c, *p, full_at=max(1, p[4] // 2))
        elif kind == "pump":
            pump(c, float(arg))
        elif kind == "check":
            check(c)
        elif kind == "say":
            print(arg)
        elif kind == "screen":
            pump(c, 1.0)
            fb = c.frame(full=True)
            bg = pixel(fb, c.width, 0, 0)
            font = load_font(__file__.rsplit("/", 3)[0] + "/components/espix_display/font_console.c")
            for line in read_screen(fb, c.width, (c.width - 8) // 8, (c.height - 8) // 16, (4, 4), bg, font):
                print("screen| " + line)
        elif kind == "pixel":
            x, y = point(arg)
            r, g, b = pixel(c.frame(full=True), c.width, x, y)
            print("pixel %d,%d %02x%02x%02x" % (x, y, r, g, b))
        elif kind == "snap":
            with open(arg, "wb") as f:
                f.write(bytes(c.frame(full=True)))
        else:
            sys.exit("unknown step: " + step)
    c.close()


if __name__ == "__main__":
    main()
