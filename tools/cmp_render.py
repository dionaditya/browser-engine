#!/usr/bin/env python3
"""Compare two renders line-by-line: text-line bands, their x extents, and ink.

Usage: cmp_render.py <a.png> <b.png> [max_lines]
Prints, for each detected text line band: y range, x range, dark pixel count,
so wrapping and vertical rhythm can be diffed numerically (no eyes needed).
"""
import sys

from PIL import Image


def bands(path, thresh=160):
    im = Image.open(path).convert("L")
    w, h = im.size
    px = im.load()
    rows = []
    for y in range(h):
        dark = 0
        for x in range(0, w, 2):
            if px[x, y] < thresh:
                dark += 1
        rows.append(dark)
    out = []
    y = 0
    while y < h:
        if rows[y] > 0:
            y0 = y
            while y < h and rows[y] > 0:
                y += 1
            y1 = y - 1
            left, right, ink = w, -1, 0
            for yy in range(y0, y1 + 1):
                for x in range(0, w, 2):
                    if px[x, yy] < thresh:
                        left = min(left, x)
                        right = max(right, x)
                        ink += 1
            out.append((y0, y1, left, right, ink))
        else:
            y += 1
    return im.size, out


a_size, a = bands(sys.argv[1])
b_size, b = bands(sys.argv[2])
limit = int(sys.argv[3]) if len(sys.argv) > 3 else 12
print(f"A {sys.argv[1]} {a_size} bands={len(a)}")
print(f"B {sys.argv[2]} {b_size} bands={len(b)}")
for i in range(min(limit, max(len(a), len(b)))):
    ra = a[i] if i < len(a) else None
    rb = b[i] if i < len(b) else None
    fa = f"y={ra[0]:5d}-{ra[1]:5d} x={ra[2]:3d}-{ra[3]:3d} ink={ra[4]:5d}" if ra else "-"
    fb = f"y={rb[0]:5d}-{rb[1]:5d} x={rb[2]:3d}-{rb[3]:3d} ink={rb[4]:5d}" if rb else "-"
    print(f"{i:3d}  {fa:38s} | {fb}")
