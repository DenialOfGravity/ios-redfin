#!/usr/bin/env python3
"""abshots-diff.py A.png B.png [...pairs]: per pair, pixels that differ, the largest channel difference, and the box they
lie in (the status bar's clock changes between shots: a box at the top is that)."""
import sys
from PIL import Image, ImageChops

a = sys.argv[1:]
for i in range(0, len(a) - 1, 2):
    x, y = Image.open(a[i]).convert('RGB'), Image.open(a[i + 1]).convert('RGB')
    if x.size != y.size:
        print(f'{a[i]} vs {a[i+1]}: sizes {x.size} {y.size}'); continue
    d = ImageChops.difference(x, y)
    box = d.getbbox()
    px = d.load()
    n = mx = 0
    if box:
        for yy in range(box[1], box[3]):
            for xx in range(box[0], box[2]):
                m = max(px[xx, yy])
                if m:
                    n += 1
                    mx = max(mx, m)
    print(f'{a[i].split("/")[-1]} vs {a[i+1].split("/")[-1]}: {n} px differ (max {mx}), box {box}')
