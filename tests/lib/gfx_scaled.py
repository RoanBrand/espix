#!/usr/bin/env python3
"""Whether a window shows the whole of testapp's gradient, scaled: `testapp gfx scaled`.

    gfx_scaled.py <host> <x> <y> <w> <h>

Red goes from nothing to full across it and green down it, and blue is what was there before.
Prints "scaled right", or how many pixels are not what their place should have.
"""

import sys
import time

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from rfb import Rfb  # noqa: E402

x0, y0, w, h = (int(v) for v in sys.argv[2:6])
c = Rfb(sys.argv[1])
c.connect()
c.pointer(0, 0, 0)      # off the window
time.sleep(0.3)
f = c.frame(full=True)
stride = c.width
c.close()

bad, rows, cols = 0, set(), set()
for y in range(h):
    for x in range(w):
        o = ((y0 + y) * stride + x0 + x) * 4
        b, g, r = f[o], f[o + 1], f[o + 2]
        if b > 24 or abs(r - 255 * x / (w - 1)) > 20 or abs(g - 255 * y / (h - 1)) > 12:
            bad += 1
            rows.add(y)
            cols.add(x)
if bad == 0:
    print("scaled right")
else:
    print("%d of %d wrong: rows %d to %d, columns %d to %d" % (bad, w * h, min(rows), max(rows), min(cols), max(cols)))
