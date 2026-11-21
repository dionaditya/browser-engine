import sys
from PIL import Image
import numpy as np

a_path, b_path = sys.argv[1], sys.argv[2]
a = np.asarray(Image.open(a_path).convert("RGB")).astype(int)
b = np.asarray(Image.open(b_path).convert("RGB")).astype(int)
print("shapes", a.shape, b.shape)
h = min(a.shape[0], b.shape[0])
w = min(a.shape[1], b.shape[1])
a = a[:h, :w]
b = b[:h, :w]
d = np.abs(a - b)
print("mean abs diff %.2f" % d.mean(), "max", d.max(),
      "| pixels off by >8/255: %.2f%%" % ((d.max(axis=2) > 8).mean() * 100))
print("ink coverage cairo %.3f  skity %.3f" % ((a < 250).mean(), (b < 250).mean()))
