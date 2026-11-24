#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# The mark as text: docs/branding/Ascii/ascii_{50,68,100,150}.txt.
#
#   python3 tools/python/mkascii.py [docs/branding/schos-mark-mask.png] [OUTDIR]
#
# Rendered from the same raster the kernel's mask is built from, so the text
# mark and the drawn one cannot drift. Each file is named for the column count
# it fits in; the mark itself is ~64 % of that wide, which leaves room for
# fastfetch's info block beside it. A terminal cell is about twice as tall as
# it is wide, so a square mark is half as many rows as columns.
#
# Flat, like the mark: '#' for ink, ' ' for none, and one softer character on
# the edge pixels so the corners read as round rather than stepped.

import os, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mklogo import read_png, ink  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "docs/branding/schos-mark-mask.png")
OUT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, "docs/branding/Ascii")


def render(w, h, nch, px, cols):
    # Crop to the ink, as mklogo does, so every size has the same margins.
    xs = [x for y in range(h) for x in range(w) if ink(px, nch, x, y, w) > 127]
    ys = [y for y in range(h) for x in range(w) if ink(px, nch, x, y, w) > 127]
    x0, x1, y0, y1 = min(xs), max(xs) + 1, min(ys), max(ys) + 1
    rows = max(1, round(cols * (y1 - y0) / (x1 - x0) / 2))
    out = []
    for r in range(rows):
        sy0 = y0 + (y1 - y0) * r // rows
        sy1 = max(sy0 + 1, y0 + (y1 - y0) * (r + 1) // rows)
        line = []
        for c in range(cols):
            sx0 = x0 + (x1 - x0) * c // cols
            sx1 = max(sx0 + 1, x0 + (x1 - x0) * (c + 1) // cols)
            tot = n = 0
            for y in range(sy0, sy1, max(1, (sy1 - sy0) // 6)):
                for x in range(sx0, sx1, max(1, (sx1 - sx0) // 6)):
                    tot += ink(px, nch, x, y, w)
                    n += 1
            v = tot / n / 255
            line.append("#" if v > 0.7 else ("+" if v > 0.3 else " "))
        out.append("".join(line).rstrip())
    return "\n".join(out) + "\n"


def main():
    w, h, nch, px = read_png(SRC)
    os.makedirs(OUT, exist_ok=True)
    for fit in (50, 68, 100, 150):
        cols = round(fit * 0.64)
        path = os.path.join(OUT, f"ascii_{fit}.txt")
        with open(path, "w") as f:
            f.write(render(w, h, nch, px, cols))
        print(f"{path}: {cols} columns")


if __name__ == "__main__":
    main()
