#!/usr/bin/env python3
"""tsample-top.py (GPU-09) [FILE]: summarize `tsample` output into top leaf/inclusive frames per loaded image.
Reads stdin or FILE containing `I <base> <path>` and `S <depth> <pc> ...` lines from `phone/tools/tsample`."""
import collections, os, sys

src = open(sys.argv[1]) if len(sys.argv) > 1 else sys.stdin
images = []
samples = []
for line in src:
    p = line.split()
    if not p:
        continue
    if p[0] == 'I' and len(p) >= 3:
        images.append((int(p[1], 16), ' '.join(p[2:])))
    elif p[0] == 'S' and len(p) >= 3:
        samples.append([int(x, 16) for x in p[2:]])

images.sort()
bases = [b for b, _ in images]

def resolve(pc):
    import bisect
    i = bisect.bisect_right(bases, pc) - 1
    if i >= 0:
        base, path = images[i]
        return f"{os.path.basename(path)}+0x{pc - base:x}"
    return f"0x{pc:x}"

leaf = collections.Counter()
incl = collections.Counter()
for stack in samples:
    if not stack:
        continue
    leaf[resolve(stack[0])] += 1
    for f in set(resolve(pc) for pc in stack):
        incl[f] += 1

n = len(samples)
print(f"tsample-top: {n} samples, {len(images)} images")
if not n:
    sys.exit(0)
print("\nTop 15 leaf PCs (on-CPU):")
for sym, cnt in leaf.most_common(15):
    print(f"  {100.0*cnt/n:5.1f}%  {cnt:4d}  {sym}")
print("\nTop 15 inclusive frames:")
for sym, cnt in incl.most_common(15):
    print(f"  {100.0*cnt/n:5.1f}%  {cnt:4d}  {sym}")
