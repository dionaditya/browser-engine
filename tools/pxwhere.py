import sys
from PIL import Image
import numpy as np

a = np.asarray(Image.open(sys.argv[1]).convert("RGB")).astype(int)
b = np.asarray(Image.open(sys.argv[2]).convert("RGB")).astype(int)
h = min(a.shape[0], b.shape[0])
w = min(a.shape[1], b.shape[1])
a, b = a[:h, :w], b[:h, :w]
d = np.abs(a - b).max(axis=2)
rows = d.mean(axis=1)
print("worst rows (y, mean diff):")
for y in np.argsort(rows)[::-1][:10]:
    print("  %4d  %.1f" % (y, rows[y]))
cols = d.mean(axis=0)
print("worst cols (x, mean diff):")
for x in np.argsort(cols)[::-1][:6]:
    print("  %4d  %.1f" % (x, cols[x]))
# Band summary in 50px slices so the report says *where*, not just "3%".
print("band means (50px):")
for y0 in range(0, h, 50):
    band = d[y0:y0 + 50]
    if band.mean() > 1.0:
        print("  y %4d-%4d  mean %.2f  max %d" % (y0, y0 + 50, band.mean(), band.max()))
out = np.zeros((h, w, 3), dtype=np.uint8)
out[..., 0] = np.clip(d * 4, 0, 255)
Image.fromarray(out).save("/tmp/pxdiff_heat.png")
print("heatmap: /tmp/pxdiff_heat.png")
