"""jcsum.py IMG JSB_BYTE_OFFSET: set the journal features Linux sets at its first
mount of a metadata_csum, 64bit volume (CSUM_V3, 64BIT, crc32c), and re-checksum
the journal superblock."""
import struct
import sys

POLY = 0x82F63B78
TABLE = []
for i in range(256):
    c = i
    for _ in range(8):
        c = (c >> 1) ^ POLY if c & 1 else c >> 1
    TABLE.append(c)


def crc32c_raw(seed, data):
    c = seed
    for b in data:
        c = TABLE[(c ^ b) & 0xFF] ^ (c >> 8)
    return c


img, off = sys.argv[1], int(sys.argv[2])
with open(img, "r+b") as f:
    f.seek(off)
    sb = bytearray(f.read(1024))
    magic, = struct.unpack_from(">I", sb, 0)
    assert magic == 0xC03B3998, "no journal superblock there"
    compat, incompat = struct.unpack_from(">II", sb, 0x24)
    struct.pack_into(">I", sb, 0x24, compat & ~0x1)          # no v1 checksums
    struct.pack_into(">I", sb, 0x28, incompat | 0x10 | 0x02)  # CSUM_V3 | 64BIT
    sb[0x50] = 4                                              # crc32c
    struct.pack_into(">I", sb, 0xFC, 0)
    struct.pack_into(">I", sb, 0xFC, crc32c_raw(0xFFFFFFFF, bytes(sb)))
    f.seek(off)
    f.write(sb)
print("journal: CSUM_V3 and 64BIT set")
