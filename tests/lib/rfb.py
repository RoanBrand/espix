#!/usr/bin/env python3
"""A minimal RFB client, for testing the desktop.

Why this exists rather than "use vncviewer": every check worth making about the
desktop is a claim about *pixels*, and a viewer gives you a window to look at
instead. Reading the framebuffer back as bytes is what lets a test say "the
title bar of the focused window is blue", "these two frames are identical", or
"this frame cost 9 KiB on the wire".

Hextile matters more than it looks. The same screen is 1,920,016 bytes as Raw --
800x600 at four bytes a pixel, whatever it contains -- and 9,516 bytes as
Hextile when it is mostly flat, which is the difference between a usable desktop
over WiFi and a slideshow. A client that only offers Raw cannot tell you which
of those the server is actually doing, and every timing it produces is a
measurement of its own bandwidth.

Only what the server implements is here: Raw, Hextile, RFB 3.8, VNC
authentication, and the 32bpp true-colour format. No CopyRect, no ZRLE, no
colour maps -- and the day the server grows one, the decoder to match belongs
here beside the others.

    c = Rfb("192.168.110.203")
    c.connect()
    fb = c.frame()
    c.pointer(736, 64, 1); c.pointer(736, 64, 0)
    fb = c.frame()

The framebuffer comes back as `w * h * 4` bytes: B, G, R, 0, which is the
little-endian 32bpp format asked for at handshake, so `fb[(y*w + x)*4 + 2]` is
red.
"""

import os
import socket
import struct
import time
import zlib

# RFB encoding numbers, and the pixel format asked for at handshake.
ENC_RAW = 0
ENC_COPYRECT = 1
ENC_HEXTILE = 5
ENC_TIGHT = 7
ENC_ZRLE = 16

# Tight's ten quality levels, as pseudo-encodings: -32 is level 0 (lossless) and
# -23 is level 9. Sending them is a client saying it will take a lossy update,
# which is what the server needs before it may send a JPEG.
ENC_TIGHT_QUALITY = list(range(-32, -22))
# A pseudo-encoding (negative 32-bit): the server can change the screen size
# under a live connection with it. The value is TigerVNC's, so the test client
# and the real one agree.
ENC_EXTENDED_DESKTOP_SIZE = -308
ENC_CURSOR = -239
ENC_POINTER_POS = -232

# The VNC authentication challenge: DES with the password left-justified and the
# *bits of each byte* reversed, which is the one detail of this that is not
# guessable and cost an afternoon.
PASSWORD = os.environ.get("ESPIX_VNC_PASSWORD", "")       # `sudo vnc password`, on the board


def _mirror(byte):
    """VNC reverses the bits of every password byte. This is why."""
    out = 0
    for i in range(8):
        out = (out << 1) | ((byte >> i) & 1)
    return out


def _vnc_key(password):
    key = [(b & 0x7F) for b in password.encode()[:8]]
    key += [0] * (8 - len(key))
    key = [_mirror(b) for b in key]
    try:
        from Crypto.Cipher import DES          # pycryptodome, if it is around
        return DES.new(bytes(key), DES.MODE_ECB)
    except ImportError:
        pass
    try:
        from cryptography.hazmat.primitives.ciphers import Cipher, modes
        try:
            from cryptography.hazmat.decrepit.ciphers.algorithms import TripleDES
        except ImportError:
            from cryptography.hazmat.primitives.ciphers.algorithms import TripleDES
        return Cipher(TripleDES(bytes(key) * 3), modes.ECB())
    except ImportError:
        return None


class RfbError(Exception):
    pass


class Reader:
    """A byte stream with look-ahead.

    Hextile is variable-length -- a uniform tile is a couple of bytes and a
    textured one is five hundred -- so there is no count to read up front and
    the decoder has to pull as it goes.
    """

    def __init__(self, sock):
        self.sock = sock
        self.buf = b""
        self.pos = 0
        self.consumed = 0

    def take(self, n):
        while len(self.buf) - self.pos < n:
            chunk = self.sock.recv(262144)
            if not chunk:
                raise EOFError("connection closed")
            self.buf += chunk
        out = self.buf[self.pos:self.pos + n]
        self.pos += n
        self.consumed += n
        if self.pos > (1 << 20):               # keep the buffer from growing
            self.buf = self.buf[self.pos:]
            self.pos = 0
        return out

    def byte(self):
        return self.take(1)[0]

    def u16(self):
        return struct.unpack(">H", self.take(2))[0]

    def u32(self):
        return struct.unpack(">I", self.take(4))[0]

    def skip(self, n):
        self.take(n)


class Rfb:
    def __init__(self, host, port=5900, password=PASSWORD, timeout=30.0,
                 raw_only=False, copyrect=True, eds=False, tight=False, zrle=False, cursor=False,
                 hextile=True, lossy=True, depth=24):
        self.host = host
        self.port = port
        self.password = password
        self.timeout = timeout
        self.raw_only = raw_only
        self.copyrect = copyrect
        self.eds = eds
        # Offer Tight. Its palettes and pixels are unpacked; its JPEGs are
        # skipped, as there is no decoder here, so the framebuffer is wrong where
        # one landed -- which is fine for asking what they cost the *server*.
        # Without `lossy` no quality is offered, and the server sends none.
        self.tight = tight
        self.lossy = lossy
        self._streams = {}
        # ZRLE: palettes and runs through one zlib stream, as TigerVNC and macOS ask for it.
        self.zrle = zrle
        self.hextile = hextile
        self.depth = depth              # macOS says 32 for the same three bytes of colour
        self._zlib = None
        # Draw the pointer here, from the shape the server sends (Cursor, PointerPos).
        self.cursor = cursor
        self.cursor_shape = None        # (w, h, hotspot x, hotspot y, opaque pixels)
        self.pointer_pos = None
        # Write each Tight JPEG out where a real decoder can be pointed at it.
        # The server's bytes are the one thing a client that skips payloads
        # cannot judge, and a JPEG a viewer cannot decode is a frozen screen.
        self.dump_jpeg = None
        self._jpeg_n = 0
        # Set to (w, h) by the ExtendedDesktopSize handler when the server
        # changes the size, so a caller can notice without polling.
        self.resized = None
        # The client's own framebuffer, which incremental updates are applied
        # to. A viewer is a long-lived framebuffer with updates painted into it,
        # not a sequence of unrelated full frames -- and asking for a full frame
        # after every event is how a drag gets measured as a whole screen per
        # motion, which is what this harness did until it was asked why.
        self.fb = None
        self.sock = None
        # One reader for the connection's life: its recv() can take the start
        # of the next message, and a reader per update threw those bytes away.
        self.reader = None
        self.width = 0
        self.height = 0
        # What actually crossed the socket, so a claim about the cost of a frame
        # is a measurement rather than a memory of one.
        self.wire = {"bytes": 0, "frames": 0, "encodings": {},
                     "tight": {"rects": 0, "bytes": 0, "sizes": {}}}

    # -- handshake ----------------------------------------------------

    def connect(self):
        self.sock = socket.create_connection((self.host, self.port), self.timeout)
        self.sock.settimeout(self.timeout)
        # Nagle off on this side too: a five-byte event coalesced with a delayed
        # ACK otherwise paces a round trip at tens of milliseconds.
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

        version = self._read(12)
        self.sock.sendall(b"RFB 003.008\n")

        count = self._read(1)[0]
        types = self._read(count)
        # "None" first when the server offers it, because a test that hashes a
        # password is testing the password and not the desktop. The VNC challenge
        # is here for the server that will not offer anything else.
        if 1 in types:
            self.sock.sendall(bytes([1]))
            result = struct.unpack(">I", self._read(4))[0]
            if result != 0:
                raise RfbError("authentication failed")
        elif 2 in types:
            self.sock.sendall(bytes([2]))
            challenge = self._read(16)
            self.sock.sendall(self._vnc_response(challenge))
            result = struct.unpack(">I", self._read(4))[0]
            if result == 1:             # RFC 6143, 7.1.3: a failure, then its reason
                reason = self._read(struct.unpack(">I", self._read(4))[0])
                raise RfbError("VNC authentication failed: " + reason.decode())
            if result != 0:
                raise RfbError("unknown security result %#x" % result)
        else:
            raise RfbError("no usable security type in %r" % (types,))

        self.sock.sendall(bytes([0]))                     # ClientInit, not shared
        self.width, self.height = struct.unpack(">HH", self._read(4))
        self._read(16)                                    # the server's format
        name_len = struct.unpack(">I", self._read(4))[0]
        self._read(name_len)

        # 32bpp, depth 24 or 32, little-endian, true colour: four bytes a pixel, so
        # the framebuffer indexes are arithmetic.
        self.sock.sendall(bytes([0, 0, 0, 0, 32, self.depth, 0, 1]) +
                          struct.pack(">HHH", 255, 255, 255) +
                          bytes([16, 8, 0, 0, 0, 0]))
        self.offer()
        return self

    def offer(self, raw_first=False):
        """Say what it takes; raw_first is how RealVNC times the line."""
        if self.raw_only:
            encodings = [ENC_RAW]
        elif self.tight:
            encodings = [ENC_TIGHT] + (ENC_TIGHT_QUALITY if self.lossy else []) + \
                        [ENC_HEXTILE, ENC_COPYRECT, ENC_RAW]
        elif self.copyrect:
            encodings = [ENC_HEXTILE, ENC_COPYRECT, ENC_RAW]
        else:
            encodings = [ENC_HEXTILE, ENC_RAW]
        if self.zrle and not self.raw_only:
            encodings.insert(0, ENC_ZRLE)
        if not self.hextile:
            encodings = [e for e in encodings if e != ENC_HEXTILE]
        if self.eds:
            encodings.append(ENC_EXTENDED_DESKTOP_SIZE)
        if self.cursor:
            encodings += [ENC_CURSOR, ENC_POINTER_POS]
        if raw_first:
            encodings = [ENC_RAW] + [e for e in encodings if e != ENC_RAW]
        self.sock.sendall(bytes([2, 0]) + struct.pack(">H", len(encodings)) +
                          b"".join(struct.pack(">i", e) for e in encodings))

    def _read(self, n):
        out = b""
        while len(out) < n:
            chunk = self.sock.recv(n - len(out))
            if not chunk:
                raise EOFError("connection closed during handshake")
            out += chunk
        return out

    def _vnc_response(self, challenge):
        cipher = _vnc_key(self.password)
        if cipher is None:
            raise RfbError("VNC authentication needs pycryptodome or cryptography")
        if hasattr(cipher, "encrypt"):                    # pycryptodome
            return cipher.encrypt(challenge)
        encryptor = cipher.encryptor()                    # cryptography
        return encryptor.update(challenge) + encryptor.finalize()

    def close(self):
        if self.sock is not None:
            try:
                self.sock.close()
            finally:
                self.sock = None

    def __enter__(self):
        return self.connect()

    def __exit__(self, *exc):
        self.close()

    # -- input --------------------------------------------------------

    def pointer(self, x, y, buttons=0):
        self.sock.sendall(bytes([5, buttons & 0xFF]) + struct.pack(">HH", x, y))

    def click(self, x, y, settle=0.2):
        self.pointer(x, y, 1)
        time.sleep(0.05)
        self.pointer(x, y, 0)
        time.sleep(settle)

    def key(self, keysym, down):
        self.sock.sendall(bytes([4, 1 if down else 0, 0, 0]) +
                          struct.pack(">I", keysym))

    def type_text(self, text, gap=0.05):
        for ch in text:
            sym = 0xFF0D if ch == "\n" else ord(ch)
            self.key(sym, True)
            time.sleep(gap / 2)
            self.key(sym, False)
            time.sleep(gap)

    # -- output -------------------------------------------------------

    def frame(self, full=False, area=None):
        """One FramebufferUpdate, into this client's framebuffer.

        Incremental by default -- which is what a viewer asks for and what makes
        a timing mean anything, because the server then sends only what changed.
        `full=True` asks for the lot, which is what a check wants when it has to
        be sure of every pixel; the first frame on a connection is always full.

        `area` (x, y, w, h) asks afresh for that part alone.

        The return is a *copy*, so a caller can hold on to it while the next
        update lands.
        """
        if self.fb is None:
            full = True

        request = bytes([3, 0 if full or area else 1]) + \
            struct.pack(">HHHH", *(area or (0, 0, self.width, self.height)))
        self.sock.sendall(request)

        if full:
            self.fb = bytearray(self.width * self.height * 4)
        fb = self.fb

        if self.reader is None or self.reader.sock is not self.sock:
            self.reader = Reader(self.sock)
        r = self.reader
        start = r.consumed
        while True:
            mtype = r.byte()
            if mtype == 0:                                  # FramebufferUpdate
                r.skip(1)
                for _ in range(r.u16()):
                    x, y, w, h = r.u16(), r.u16(), r.u16(), r.u16()
                    enc = struct.unpack(">i", r.take(4))[0]
                    # One raw pixel is the server's "nothing has changed".
                    key = "still" if (enc, w, h) == (ENC_RAW, 1, 1) else \
                        {ENC_RAW: "raw", ENC_HEXTILE: "hextile"}.get(enc, enc)
                    self.wire["encodings"][key] = \
                        self.wire["encodings"].get(key, 0) + 1
                    if enc == ENC_RAW:
                        self._raw(fb, x, y, w, h, r)
                    elif enc == ENC_HEXTILE:
                        self._hextile(fb, x, y, w, h, r)
                    elif enc == ENC_COPYRECT:
                        self._copyrect(fb, x, y, w, h, r)
                    elif enc == ENC_ZRLE:
                        self._zrle(fb, x, y, w, h, r)
                    elif enc == ENC_TIGHT:
                        self._tight(fb, x, y, w, h, r)
                    elif enc == ENC_EXTENDED_DESKTOP_SIZE:
                        self._extended_desktop_size(r)
                    elif enc == ENC_CURSOR:
                        r.take(w * h * 4)
                        mask = r.take(((w + 7) // 8) * h)
                        self.cursor_shape = (w, h, x, y, sum(bin(b).count("1") for b in mask))
                    elif enc == ENC_POINTER_POS:
                        self.pointer_pos = (x, y)
                    else:
                        raise RfbError("server sent encoding %d, unasked" % enc)
                self.wire["bytes"] += r.consumed - start
                self.wire["frames"] += 1
                # self.fb, not fb: an ExtendedDesktopSize rectangle replaces it.
                return bytearray(self.fb)
            elif mtype == 1:                                # SetColourMapEntries
                r.skip(3)
                r.u16()
                r.skip(r.u16() * 6)
            elif mtype == 2:                                # Bell
                pass
            elif mtype == 3:                                # ServerCutText
                r.skip(3)
                r.skip(r.u32())
            else:
                raise RfbError("unexpected server message %d" % mtype)

    def _copyrect(self, fb, x, y, w, h, r):
        """Four bytes: where to copy from. The pixels are the ones already in
        this framebuffer, which is the whole point -- a dragged window costs a
        header instead of a rectangle of pixels."""
        sx, sy = r.u16(), r.u16()
        # Overlapping, as a dragged window is: moving down, the last row first, or a row is
        # written before it has been read. Within a row the slice is copied before it lands.
        rows = range(h - 1, -1, -1) if y > sy else range(h)
        for row in rows:
            src = ((sy + row) * self.width + sx) * 4
            dst = ((y + row) * self.width + x) * 4
            fb[dst:dst + w * 4] = fb[src:src + w * 4]

    def _tight(self, fb, x, y, w, h, r):
        """One Tight rectangle: a JPEG, skipped and counted; one colour; or a zlib
        stream of pixels, or of numbers in the palette before it.

        The control byte's high nibble is the subencoding and its low nibble
        says which zlib streams to reset.
        """
        ctl = r.byte()
        sub = ctl >> 4
        for i in range(4):
            if ctl >> i & 1:
                self._streams.pop(i, None)

        if sub == 0x09:                              # JPEG
            n = self._tight_len(r)
            data = r.take(n)
            self.wire["tight"]["rects"] += 1
            self.wire["tight"]["bytes"] += n
            self.wire["tight"]["sizes"][(w, h)] = \
                self.wire["tight"]["sizes"].get((w, h), 0) + 1
            # The JPEG's own size against the rectangle that claims it: they
            # have to agree, and a codec working in 16-pixel blocks can make
            # them disagree for a rectangle that is not a multiple of one.
            jw, jh = self._jpeg_size(data)
            if self.dump_jpeg and self._jpeg_n < 40:
                with open("%s-%03d.jpg" % (self.dump_jpeg, self._jpeg_n), "wb") as fh:
                    fh.write(data)
                self._jpeg_n += 1
            if (jw, jh) != (w, h):
                self.wire["tight"]["mismatch"] = \
                    self.wire["tight"].get("mismatch", []) + [(w, h, jw, jh)]
        elif sub == 0x08:                            # solid fill
            c = r.take(3)
            self._tight_put(fb, x, y, w, h, c[::-1] + b"\0", bytes(w * h))
        elif sub < 0x08:
            pal, bpp = None, 3
            if sub & 0x04:
                f = r.byte()
                if f == 1:
                    n = r.byte() + 1
                    if n == 2:
                        raise RfbError("a Tight palette of two, which goes as bits")
                    rgb, bpp = r.take(n * 3), 1
                    pal = b"".join(rgb[i * 3:i * 3 + 3][::-1] + b"\0" for i in range(n))
                elif f != 0:
                    raise RfbError("Tight filter %d" % f)
            want = w * h * bpp
            if want < 12:
                data = r.take(want)
            else:
                z = self._streams.setdefault(sub & 3, zlib.decompressobj())
                data = z.decompress(r.take(self._tight_len(r)))
            if len(data) != want:
                raise RfbError("Tight: %d bytes for %d" % (len(data), want))
            self._tight_put(fb, x, y, w, h, pal, data)
        else:
            raise RfbError("Tight subencoding %#x" % sub)

    def _tight_put(self, fb, x, y, w, h, pal, data):
        for row in range(h):
            if pal is None:
                line = bytearray(w * 4)
                part = data[row * w * 3:(row + 1) * w * 3]
                line[0::4], line[1::4], line[2::4] = part[2::3], part[1::3], part[0::3]
            else:
                line = b"".join(pal[i * 4:i * 4 + 4] for i in data[row * w:(row + 1) * w])
            at = ((y + row) * self.width + x) * 4
            fb[at:at + w * 4] = line

    @staticmethod
    def _jpeg_size(data):
        """The width and height out of a JPEG's SOF marker, or (0, 0)."""
        i = 2
        while i + 9 < len(data):
            if data[i] != 0xFF:
                return (0, 0)
            m = data[i + 1]
            if m in (0xD8, 0xD9) or 0xD0 <= m <= 0xD7:
                i += 2
                continue
            ln = (data[i + 2] << 8) | data[i + 3]
            if m in (0xC0, 0xC1, 0xC2):
                return ((data[i + 7] << 8) | data[i + 8],
                        (data[i + 5] << 8) | data[i + 6])
            if m == 0xDA:
                return (0, 0)
            i += 2 + ln
        return (0, 0)

    @staticmethod
    def _tight_len(r):
        """The length that precedes a Tight payload: 7 bits a byte."""
        b = r.byte()
        n = b & 0x7F
        if b & 0x80:
            b = r.byte()
            n |= (b & 0x7F) << 7
            if b & 0x80:
                n |= r.byte() << 14
        return n

    def _zrle(self, fb, x, y, w, h, r):
        """RFC 6143 7.7.6: a length, then zlib data that continues one stream per connection.
        Pixels are 3-byte CPIXELs for this 32bpp format."""
        n = r.u32()
        if self._zlib is None:
            self._zlib = zlib.decompressobj()
        data = self._zlib.decompress(r.take(n))
        p = 0

        def cpix():
            nonlocal p
            v = data[p:p + 3] + b"\x00"
            p += 3
            return v

        def run():
            nonlocal p
            total = 1
            while True:
                b = data[p]
                p += 1
                total += b
                if b != 255:
                    return total

        for ty in range(0, h, 64):
            th = min(64, h - ty)
            for tx in range(0, w, 64):
                tw = min(64, w - tx)
                sub = data[p]
                p += 1
                tile = []
                if sub == 0:
                    tile = [cpix() for _ in range(tw * th)]
                elif sub == 1:
                    tile = [cpix()] * (tw * th)
                elif 2 <= sub <= 16:
                    pal = [cpix() for _ in range(sub)]
                    bits = 1 if sub == 2 else 2 if sub <= 4 else 4
                    for _ in range(th):
                        acc, nb, row = 0, 0, []
                        while len(row) < tw:
                            if nb == 0:
                                acc, nb = data[p], 8
                                p += 1
                            nb -= bits
                            row.append(pal[(acc >> nb) & ((1 << bits) - 1)])
                        tile += row
                elif sub == 128:
                    while len(tile) < tw * th:
                        c = cpix()
                        tile += [c] * run()
                elif sub >= 130:
                    pal = [cpix() for _ in range(sub - 128)]
                    while len(tile) < tw * th:
                        i = data[p]
                        p += 1
                        tile += [pal[i & 0x7F]] * (run() if i & 0x80 else 1)
                else:
                    raise RfbError("ZRLE subencoding %d" % sub)
                for row in range(th):
                    o = ((y + ty + row) * self.width + x + tx) * 4
                    fb[o:o + tw * 4] = b"".join(tile[row * tw:(row + 1) * tw])

    def _raw(self, fb, x, y, w, h, r):
        data = r.take(w * h * 4)
        for row in range(h):
            o = ((y + row) * self.width + x) * 4
            fb[o:o + w * 4] = data[row * w * 4:(row + 1) * w * 4]

    def _extended_desktop_size(self, r):
        """The server changed the screen size -- one screen, at the origin.

        Resize our framebuffer and record it. The caller asks again for the new
        area, which is what makes a resize live rather than a reconnect.
        """
        n = r.byte()
        r.skip(3)                       # padding, per the spec
        w = h = 0
        for _ in range(n):
            r.u32()                     # screen id
            r.u16()                     # x
            r.u16()                     # y
            w = r.u16()
            h = r.u16()
            r.u32()                     # flags
        if w and h:
            self.width, self.height = w, h
            self.fb = bytearray(w * h * 4)
            self.resized = (w, h)

    def _hextile(self, fb, x, y, w, h, r):
        """Tiles are counted from the *rectangle's* corner. RFC 6143: "the
        rectangle is split into tiles starting at the top left", with the last
        tile in a row short when the width is not a multiple of 16 -- and that
        is what the server encodes, not framebuffer-aligned tiles."""
        for ty in range(0, h, 16):
            th = min(16, h - ty)
            for tx in range(0, w, 16):
                tw = min(16, w - tx)
                sub = r.byte()
                bg = fg = None
                if sub & 0x02:                              # BackgroundSpecified
                    bg = r.take(4)
                if sub & 0x04:                              # ForegroundSpecified
                    fg = r.take(4)
                if sub & 0x01:                              # a Raw tile
                    for row in range(th):
                        o = ((y + ty + row) * self.width + x + tx) * 4
                        fb[o:o + tw * 4] = r.take(tw * 4)
                    continue

                for row in range(th):
                    o = ((y + ty + row) * self.width + x + tx) * 4
                    fb[o:o + tw * 4] = bg * tw

                if not sub & 0x08:                          # AnySubrects
                    continue
                coloured = sub & 0x10
                for _ in range(r.byte()):
                    colour = r.take(4) if coloured else fg
                    sxy, swh = r.byte(), r.byte()
                    sx, sy = sxy >> 4, sxy & 0x0F
                    sw = min((swh >> 4) + 1, tw - sx)
                    sh = min((swh & 0x0F) + 1, th - sy)
                    if sw <= 0:
                        continue
                    for row in range(sy, sy + sh):
                        o = ((y + ty + row) * self.width + x + tx + sx) * 4
                        fb[o:o + sw * 4] = colour * sw


# -- reading a framebuffer back ---------------------------------------

def pixel(fb, w, x, y):
    o = (y * w + x) * 4
    return fb[o + 2], fb[o + 1], fb[o]          # R, G, B


def count_differing(a, b):
    return sum(1 for i in range(0, len(a), 4) if a[i:i + 4] != b[i:i + 4])


def load_font(path="components/espix_display/font_console.c"):
    """The console's 8x16 font (Terminus, regular), read out of the C table it lives in.

    A dict from sixteen row bytes, the leftmost pixel in the top bit, to the
    character -- what `read_screen` matches a cell against.
    """
    import re

    with open(path) as f:
        src = f.read()
    cps = [int(v, 16) for v in re.findall(r"0x([0-9A-F]{4,5})",
                                          re.search(r"espix_font16_cps\[.*?\] = \{(.*?)\};", src, re.S).group(1))]
    table = re.search(r"espix_font16_regular\[.*?\] = \{(.*?)\n\};", src, re.S).group(1)
    rows = [tuple(int(v, 16) for v in re.findall(r"0x([0-9a-f]{2})", line))
            for line in table.strip().split("\n")]
    if len(rows) != len(cps) or any(len(r) != 16 for r in rows):
        raise RfbError("font table looks wrong: %d code points, %d glyphs" % (len(cps), len(rows)))
    font = {}
    for cp, bits in zip(cps, rows):
        if any(bits):
            font.setdefault(bits, chr(cp))     # where two glyphs are one bitmap, the lower code point: '-' over '–'
    return font


def read_screen(fb, w, cols, rows, origin, bg, font):
    """Decode a grid of 8x16 cells back into text.

    This is what makes "the console printed the command" a test rather than a
    count of lit pixels that happened to go up: the screen is read the same way
    it was written, through the font. A pixel is ink when it is not the
    background colour `bg`; bold and coloured text read the same as plain only
    where the glyphs agree, which for a check of plain output is the point.
    """
    lines = []
    for r in range(rows):
        line = ""
        for c in range(cols):
            x0, y0 = origin[0] + c * 8, origin[1] + r * 16
            bits = tuple(sum((0x80 >> x) for x in range(8) if pixel(fb, w, x0 + x, y0 + y) != bg)
                         for y in range(16))
            line += " " if not any(bits) else font.get(bits, "?")
        lines.append(line.rstrip())
    return lines


def count_in(fb, w, r, colour, tol=0):
    """How many pixels in a rectangle are within `tol` of a colour, per channel.
    The way to ask "did the focused title bar get drawn here" without trusting
    an eye that is not there."""
    x0, y0, x1, y1 = r
    n = 0
    for y in range(y0, y1):
        for x in range(x0, x1):
            p = pixel(fb, w, x, y)
            if all(abs(p[i] - colour[i]) <= tol for i in range(3)):
                n += 1
    return n
