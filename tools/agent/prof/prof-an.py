#!/usr/bin/env python3
"""prof-an.py FILE.hmt [...]: per scene: frames' GPU, passes by signature, draws by (program, area class)."""
import collections, re, statistics as st, sys

KV = re.compile(r'(\w+)=([^\s]+)')


def pc(xs, q):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(q / 100 * (len(xs) - 1)))] if xs else 0.0


def area_class(a, W=1125, H=2436):
    x, y, w, h = [int(v) for v in a.split(',')]
    frac = (w * h) / (W * H)
    if frac > 0.9:
        return 'full'
    if frac > 0.4:
        return 'half+'
    if frac > 0.1:
        return '10-40%'
    return 'small'


def scene(path, top):
    C, P, D = {}, collections.defaultdict(list), collections.defaultdict(list)
    for line in open(path, errors='replace'):
        if line.startswith('C '):
            p = line.split()
            C[int(p[1])] = dict(KV.findall(line))
        elif line.startswith('P '):
            p = line.split()
            kv = dict(KV.findall(line))
            P[int(p[1])].append((p[3], p[4], int(kv.get('draws', 0)), float(kv.get('gpu', 0))))
        elif line.startswith('D '):
            p = line.split()
            kv = dict(KV.findall(line))
            name = line.rstrip('\n').split()[-1]
            D[int(p[1])].append((int(kv['pass']), kv['area'], int(kv.get('gmem', 0)), float(kv.get('gpu', -1)),
                                 int(kv.get('fsw', 0)), name))
    fr = [i for i, c in C.items() if c.get('fr') == '1']
    gpu = [float(C[i]['gpu']) / 1000 for i in fr if 'gpu' in C[i]]
    tot = sum(gpu)
    print(f"== {path.split('/')[-1]}: {len(fr)} display frames, GPU/frame p50 {pc(gpu, 50):.1f} p90 {pc(gpu, 90):.1f} "
          f"max {max(gpu) if gpu else 0:.1f} ms, >11.1 ms: {100 * sum(1 for g in gpu if g > 11.1) / max(1, len(gpu)):.0f}%, "
          f"total {tot:.0f} ms")
    # passes by signature (kind, WxH); share of display-frame GPU
    sig = collections.defaultdict(lambda: [0, 0.0, 0])
    for i in fr:
        for kind, wh, nd, g in P.get(i, []):
            s = sig[(kind, wh)]
            s[0] += 1; s[1] += g / 1000; s[2] += nd
    print(f"  passes (display frames): {'kind':6s} {'WxH':11s} {'n':>5s} {'per frame':>9s} {'mean ms':>8s} {'draws/pass':>10s} {'share':>6s}")
    for (kind, wh), (n, g, nd) in sorted(sig.items(), key=lambda kv: -kv[1][1])[:top]:
        print(f"    {kind:6s} {wh:11s} {n:5d} {n / max(1, len(fr)):9.2f} {g / n:8.2f} {nd / n:10.1f} {100 * g / tot if tot else 0:5.1f}%")
    # draws: sysmem only (stamped)
    dk = collections.defaultdict(lambda: [0, 0.0, set()])
    stamped = 0.0
    disp_w, disp_h = 1125, 2436
    best_area = 0
    for i in fr:
        for _, wh, _, _ in P.get(i, []):
            if 'x' in wh:
                pw, ph = (int(v) for v in wh.split('x', 1))
                if pw * ph > best_area:
                    best_area, disp_w, disp_h = pw * ph, pw, ph
    for i in fr:
        for pi, a, gm, g, fsw, name in D.get(i, []):
            if g < 0:
                continue
            k = (name, area_class(a, disp_w, disp_h), fsw)
            dk[k][0] += 1; dk[k][1] += g / 1000; dk[k][2].add(a)
            stamped += g / 1000
    print(f"  draws (sysmem, stamped {stamped:.0f} ms = {100 * stamped / tot if tot else 0:.0f}% of frame GPU): top by total")
    for (name, ac, fsw), (n, g, areas) in sorted(dk.items(), key=lambda kv: -kv[1][1])[:top]:
        ex = sorted(areas)[0]
        print(f"    {g:7.1f} ms {100 * g / tot if tot else 0:5.1f}%  n {n:5d} mean {g / n:6.2f} ms  {ac:6s} fsw {fsw:4d} "
              f"e.g. {ex}  {name[:70]}")


for f in sys.argv[1:]:
    scene(f, 12)
