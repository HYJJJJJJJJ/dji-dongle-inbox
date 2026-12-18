#!/usr/bin/env python3
"""Render the home-screen icon (web/icon.png, 180x180) without any imaging
library: green gradient, white speech bubble, signal bars. iOS ignores SVG for
apple-touch-icon, so the PNG is needed; web/icon.svg is the same drawing.

Usage: python3 -I tools/mkicon.py web/icon.png
"""
import struct
import sys
import zlib

W = H = 180
SS = 4  # supersampling per axis

TOP = (0x3D, 0xD6, 0x6C)
BOT = (0x16, 0x9C, 0x45)
WHITE = (255, 255, 255)
BAR = (0x1F, 0xA8, 0x4F)

BUBBLE = (28, 38, 152, 126, 28)  # x0, y0, x1, y1, radius
TAIL = ((46, 112), (36, 150), (84, 122))
BARS = [(52 + i * 22, 106 - (14 + 12 * i), 52 + i * 22 + 14, 106) for i in range(4)]


def in_rrect(x, y, r):
    x0, y0, x1, y1, rad = r
    if x < x0 or x > x1 or y < y0 or y > y1:
        return False
    cx = min(max(x, x0 + rad), x1 - rad)
    cy = min(max(y, y0 + rad), y1 - rad)
    return (x - cx) ** 2 + (y - cy) ** 2 <= rad * rad


def in_tri(x, y, t):
    (ax, ay), (bx, by), (cx, cy) = t
    d1 = (x - bx) * (ay - by) - (ax - bx) * (y - by)
    d2 = (x - cx) * (by - cy) - (bx - cx) * (y - cy)
    d3 = (x - ax) * (cy - ay) - (cx - ax) * (y - ay)
    neg = d1 < 0 or d2 < 0 or d3 < 0
    pos = d1 > 0 or d2 > 0 or d3 > 0
    return not (neg and pos)


def bar_rect(b):
    x0, y0, x1, y1 = b
    return (x0, y0, x1, y1, 3)


def sample(x, y):
    for b in BARS:
        if in_rrect(x, y, bar_rect(b)):
            return BAR
    if in_rrect(x, y, BUBBLE) or in_tri(x, y, TAIL):
        return WHITE
    t = y / H
    return tuple(round(TOP[k] + (BOT[k] - TOP[k]) * t) for k in range(3))


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "web/icon.png"
    rows = bytearray()
    for py in range(H):
        rows.append(0)
        for px in range(W):
            acc = [0, 0, 0]
            for sy in range(SS):
                for sx in range(SS):
                    c = sample(px + (sx + 0.5) / SS, py + (sy + 0.5) / SS)
                    for k in range(3):
                        acc[k] += c[k]
            rows.extend(round(a / (SS * SS)) for a in acc)

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(rows), 9))
    png += chunk(b"IEND", b"")
    with open(out, "wb") as f:
        f.write(png)
    print(f"{out}: {len(png)} bytes", file=sys.stderr)


if __name__ == "__main__":
    main()
