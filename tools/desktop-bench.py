#!/usr/bin/env python3
"""What the desktop costs a viewer: first paint, a window drag, a keystroke, a long listing.

    desktop-bench.py <host> --title X,Y [--type-at X,Y] [--listing CMD]
    desktop-bench.py <host> --find-title RRGGBB ...

The desktop must already be up with a terminal open; --title is a point on that
window's title bar (from `desktop ls`), or --find-title finds the focused title
bar by colour. Every figure is what crossed the socket, measured by the RFB client.
"""

import argparse
import sys
import time

sys.path.insert(0, __file__.rsplit("/", 2)[0] + "/tests/lib")
from rfb import Rfb  # noqa: E402

EMPTY = 4  # an update with no rectangles: the server's liveness reply


def point(s):
    x, y = s.split(",")
    return int(x), int(y)


def find_title(fb, w, h, rgb, run=200):
    """The first row holding a run of `run` pixels of the title colour: a title bar, not a taskbar button."""
    want = [(rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF]
    for y in range(h):
        n = 0
        for x in range(w):
            i = (y * w + x) * 4
            if all(abs(fb[i + 2 - k] - want[k]) <= 10 for k in range(3)):
                n += 1
                if n >= run:
                    return x - run + 40, y + 6
            else:
                n = 0
    return None


def update(c):
    """One incremental update: (bytes, seconds, encodings seen)."""
    before = dict(c.wire["encodings"])
    b0 = c.wire["bytes"]
    t0 = time.monotonic()
    c.frame()
    enc = {k: v - before.get(k, 0) for k, v in c.wire["encodings"].items() if v != before.get(k, 0)}
    return c.wire["bytes"] - b0, time.monotonic() - t0, enc


def settle(c, quiet=1.0, limit=60.0):
    """Updates until `quiet` seconds pass with nothing changing: (bytes, seconds to the last change)."""
    start = time.monotonic()
    last = start
    total = 0
    while time.monotonic() - last < quiet and time.monotonic() - start < limit:
        n, _, _ = update(c)
        if n > EMPTY:
            total += n
            last = time.monotonic()
    return total, last - start


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host")
    ap.add_argument("--title", type=point)
    ap.add_argument("--find-title", type=lambda s: int(s, 16))
    ap.add_argument("--type-at", type=point, help="a point in the terminal, to focus it")
    ap.add_argument("--listing", default="cat /home/esp/l500")
    ap.add_argument("--steps", type=int, default=40)
    ap.add_argument("--quiet", type=float, default=2.0, help="seconds without a change that end the listing")
    ap.add_argument("--hextile", action="store_true", help="offer only Hextile, not ZRLE")
    a = ap.parse_args()

    c = Rfb(a.host, zrle=not a.hextile)
    t0 = time.monotonic()
    c.connect()
    c.frame(full=True)
    print("first paint: %d bytes in %.0f ms (%dx%d)" %
          (c.wire["bytes"], (time.monotonic() - t0) * 1000, c.width, c.height))
    settle(c, quiet=0.6)

    title = a.title
    if title is None and a.find_title is not None:
        title = find_title(c.fb, c.width, c.height, a.find_title)
    if title is None:
        sys.exit("no title bar point: pass --title X,Y or --find-title RRGGBB")

    # Drag: press, move 4 px at a time right and down, one update per motion, release.
    x, y = title
    c.pointer(x, y, 0)
    settle(c, quiet=0.4)
    c.pointer(x, y, 1)
    settle(c, quiet=0.4)
    sizes, times, copies = [], [], 0
    for i in range(1, a.steps + 1):
        c.pointer(x + 4 * i, y + 2 * i, 1)
        n, dt, enc = update(c)
        if n <= EMPTY:
            n2, dt2, enc2 = update(c)
            n, dt = n + n2, dt + dt2
            enc = {k: enc.get(k, 0) + enc2.get(k, 0) for k in set(enc) | set(enc2)}
        sizes.append(n)
        times.append(dt)
        copies += enc.get(1, 0)
    c.pointer(x + 4 * a.steps, y + 2 * a.steps, 0)
    rel, _ = settle(c, quiet=0.6)
    sizes.sort()
    print("drag: %d motions, median %d bytes, mean %d, max %d, %d CopyRect; median round trip %.1f ms; release %d bytes" %
          (len(sizes), sizes[len(sizes) // 2], sum(sizes) // len(sizes), sizes[-1], copies,
           sorted(times)[len(times) // 2] * 1000, rel))

    # Keystrokes: focus the terminal, then one character and its echo at a time.
    if a.type_at:
        tx, ty = a.type_at
    else:
        tx, ty = x + 4 * a.steps, y + 2 * a.steps + 60
    c.pointer(tx, ty, 0)
    settle(c, quiet=0.4)
    c.click(tx, ty)
    settle(c, quiet=0.4)
    ks, kt = [], []
    for ch in "abcdefghijklmnop":
        b0 = c.wire["bytes"]
        t1 = time.monotonic()
        c.key(ord(ch), True)
        c.key(ord(ch), False)
        n = 0
        while n <= EMPTY and time.monotonic() - t1 < 2.0:
            n, _, _ = update(c)
        kt.append(time.monotonic() - t1)
        ks.append(c.wire["bytes"] - b0)
        time.sleep(0.05)
    c.key(0xFF0D, True)
    c.key(0xFF0D, False)
    settle(c, quiet=0.5)
    ks.sort()
    kt.sort()
    print("keystroke: median %d bytes, median key-to-update %.1f ms" % (ks[len(ks) // 2], kt[len(kt) // 2] * 1000))

    # A long listing: type it, then measure until the screen stops changing.
    c.type_text(a.listing, gap=0.05)
    settle(c, quiet=0.4)
    c.key(0xFF0D, True)
    c.key(0xFF0D, False)
    n, dt = settle(c, quiet=a.quiet)
    print("listing '%s': settled in %.2f s, %d bytes" % (a.listing, dt, n))
    c.close()


if __name__ == "__main__":
    main()
