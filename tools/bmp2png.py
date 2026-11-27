#!/usr/bin/env python3
"""Convert 24-bit BMP frame dumps to PNG (no dependencies). Usage: bmp2png.py in.bmp out.png [scale]"""
import struct, sys, zlib

def main():
    src, dst = sys.argv[1], sys.argv[2]
    scale = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    d = open(src, "rb").read()
    off = struct.unpack_from("<I", d, 10)[0]
    w, h = struct.unpack_from("<ii", d, 18)
    stride = (w * 3 + 3) & ~3
    rows = []
    for y in range(h):
        r = d[off + (h - 1 - y) * stride: off + (h - 1 - y) * stride + w * 3]
        rgb = bytearray()
        for x in range(w):
            b, g, rr = r[3 * x], r[3 * x + 1], r[3 * x + 2]
            rgb += bytes((rr, g, b)) * scale
        for _ in range(scale):
            rows.append(b"\x00" + bytes(rgb))
    raw = zlib.compress(b"".join(rows), 9)
    def chunk(t, data):
        c = struct.pack(">I", len(data)) + t + data
        return c + struct.pack(">I", zlib.crc32(t + data) & 0xFFFFFFFF)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w * scale, h * scale, 8, 2, 0, 0, 0)) + \
        chunk(b"IDAT", raw) + chunk(b"IEND", b"")
    open(dst, "wb").write(png)

if __name__ == "__main__":
    main()
