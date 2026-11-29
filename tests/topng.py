#!/usr/bin/env python3
"""Raw RGBA pixels -> PNG. usage: topng.py <raw> <width> <height> <png> [round]
With 'round', pixels outside of the round screen become grey, and the number of
drawn pixels among them is an error."""
import struct
import sys
import zlib

raw, w, h, png = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
data = bytearray(open(raw, 'rb').read())
assert len(data) == w * h * 4
cut = 0
if 'round' in sys.argv[5:]:
    for y in range(h):
        for x in range(w):
            if (2 * x + 1 - w) ** 2 + (2 * y + 1 - h) ** 2 > w * w:
                o = (y * w + x) * 4
                cut += data[o:o + 3] != b'\0\0\0'
                data[o:o + 4] = b'\x60\x60\x60\xff'
rows = b''.join(b'\0' + bytes(data[y * w * 4:(y + 1) * w * 4]) for y in range(h))


def chunk(kind, body):
    return struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body))


open(png, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0))
                      + chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))
if cut:
    sys.exit(f'{png}: {cut} pixels outside of the round screen')
