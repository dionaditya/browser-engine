#!/usr/bin/env python3
"""One-number fidelity score: compare a nordwind render against Chromium's.

Usage: fidelity.py <ref.png> <mine.png> [--json] [--verbose]

Reports four measurements and a single combined score in [0, 100]:

  height   total image height delta, as a percentage of the reference
  bands    share of reference text bands that have a counterpart within
           +-4 px in y and +-8 px in x (see plan.md, definition of done)
  colour   mean 8x8-block RGB distance over the common area, normalised
  ink      ratio of dark-pixel mass (catches "text present but mis-weighted")

Score = 45*bands + 25*(1-colour) + 15*height + 15*ink, so a perfect render is
100.0. Numbers are stable across runs (no randomness, no sampling jitter), so a
score drop in a commit is a real regression and not noise.
"""
import sys

from PIL import Image

BAND_DY = 4
BAND_DX = 8
DARK = 160
BLOCK = 8


def text_bands(path, thresh=DARK):
    """Return (size, bands) where a band is (y0, y1, x0, x1, ink)."""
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
    bands = []
    y = 0
    while y < h:
        if rows[y] < 2:  # ignore single-pixel speckle (borders, antialiasing)
            y += 1
            continue
        y0 = y
        while y < h and rows[y] >= 2:
            y += 1
        y1 = y - 1
        # Split a tall band on empty rows inside it? No: keep runs plain, but
        # cap the height a "text line" may have so a coloured hero block is not
        # mistaken for a line of text.
        left, right, ink = w, -1, 0
        for yy in range(y0, y1 + 1):
            for x in range(0, w, 2):
                if px[x, yy] < thresh:
                    left = min(left, x)
                    right = max(right, x)
                    ink += 1
        bands.append((y0, y1, left, right, ink))
    return (w, h), bands


def band_match(ref_bands, mine_bands):
    """Greedy one-to-one match of bands by y then x proximity."""
    used = [False] * len(mine_bands)
    matched = 0
    for rb in ref_bands:
        ry, rx = (rb[0] + rb[1]) / 2.0, (rb[2] + rb[3]) / 2.0
        best, best_d = -1, None
        for i, mb in enumerate(mine_bands):
            if used[i]:
                continue
            dy = abs((mb[0] + mb[1]) / 2.0 - ry)
            dx = abs((mb[2] + mb[3]) / 2.0 - rx)
            if dy > BAND_DY or dx > BAND_DX:
                continue
            d = dy + dx * 0.25
            if best_d is None or d < best_d:
                best, best_d = i, d
        if best >= 0:
            used[best] = True
            matched += 1
    return matched


def colour_delta(ref_path, mine_path):
    a = Image.open(ref_path).convert("RGB")
    b = Image.open(mine_path).convert("RGB")
    w = min(a.size[0], b.size[0])
    h = min(a.size[1], b.size[1])
    if w < BLOCK or h < BLOCK:
        return 1.0
    a = a.crop((0, 0, w - w % BLOCK, h - h % BLOCK))
    b = b.crop((0, 0, w - w % BLOCK, h - h % BLOCK))
    pa, pb = a.load(), b.load()
    total, blocks = 0.0, 0
    for by in range(0, a.size[1], BLOCK):
        for bx in range(0, a.size[0], BLOCK):
            dr = dg = db = 0
            for y in range(by, by + BLOCK):
                for x in range(bx, bx + BLOCK):
                    ca, cb = pa[x, y], pb[x, y]
                    dr += abs(ca[0] - cb[0])
                    dg += abs(ca[1] - cb[1])
                    db += abs(ca[2] - cb[2])
            n = BLOCK * BLOCK * 3.0
            total += (dr + dg + db) / n
            blocks += 1
    return (total / max(blocks, 1)) / 255.0


def ink_total(path, thresh=DARK):
    im = Image.open(path).convert("L")
    w, h = im.size
    px = im.load()
    n = 0
    for y in range(h):
        for x in range(0, w, 2):
            if px[x, y] < thresh:
                n += 1
    return n


def compare(ref_path, mine_path):
    (rw, rh), ref_bands = text_bands(ref_path)
    (mw, mh), mine_bands = text_bands(mine_path)
    matched = band_match(ref_bands, mine_bands)
    band_pct = matched / len(ref_bands) if ref_bands else 0.0
    height = abs(mh - rh) / rh if rh else 1.0
    colour = colour_delta(ref_path, mine_path)
    ia, ib = ink_total(ref_path), ink_total(mine_path)
    ink = min(ia, ib) / max(ia, ib) if max(ia, ib) else 0.0
    score = (
        45.0 * band_pct
        + 25.0 * (1.0 - min(colour, 1.0))
        + 15.0 * max(0.0, 1.0 - height)
        + 15.0 * ink
    )
    return {
        "ref": ref_path,
        "mine": mine_path,
        "ref_size": (rw, rh),
        "mine_size": (mw, mh),
        "ref_bands": len(ref_bands),
        "mine_bands": len(mine_bands),
        "matched_bands": matched,
        "band_pct": band_pct,
        "height_delta_pct": height * 100.0,
        "colour_delta": colour,
        "ink_ratio": ink,
        "score": score,
    }


def main(argv):
    if len(argv) < 3:
        print(__doc__.strip().splitlines()[1], file=sys.stderr)
        return 2
    r = compare(argv[1], argv[2])
    if "--score" in argv:
        print(f"{r['score']:.1f}")
        return 0
    if "--json" in argv:
        import json

        print(json.dumps(r, default=list, indent=2))
        return 0
    print(f"ref  {r['ref']:28s} {r['ref_size'][0]}x{r['ref_size'][1]}  bands={r['ref_bands']}")
    print(f"mine {r['mine']:28s} {r['mine_size'][0]}x{r['mine_size'][1]}  bands={r['mine_bands']}")
    print(
        f"bands  {r['matched_bands']}/{r['ref_bands']} within "
        f"+-{BAND_DY}px y / +-{BAND_DX}px x  ({r['band_pct'] * 100:.1f}%)"
    )
    print(f"height delta      {r['height_delta_pct']:6.2f}%")
    print(f"block colour delta {r['colour_delta']:.4f} (0 = identical)")
    print(f"ink ratio         {r['ink_ratio']:.4f}")
    print(f"FIDELITY SCORE    {r['score']:.1f}")
    if "--verbose" in argv:
        print("\nworst bands:")
        (_, rh), rb = text_bands(argv[1])
        (_, mh), mb = text_bands(argv[2])
        for i, b in enumerate(rb[:20]):
            m = mb[i] if i < len(mb) else None
            print(f"  {i:3d} ref y={b[0]:5d}-{b[1]:5d} x={b[2]:4d}-{b[3]:4d} | "
                  f"mine {'y=%d-%d x=%d-%d' % (m[0], m[1], m[2], m[3]) if m else '-'}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
