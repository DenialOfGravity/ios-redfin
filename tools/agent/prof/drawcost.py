#!/usr/bin/env python3
"""drawcost.py (GPU-05) FILE.hmt [--min-draws N] [--size WxH] [--top K]: per draw index of the big passes (WxH, default
1125x2436, >= N draws, default 40) in an HM_TRACE=2 + HM_TRACE_DRAW_TS=1 trace: frames seen, median and p90 GPU us,
the share of the pass, shader words and area (the most common one at that index). The draw index matches the
HM_PREFIX_DUMP pass dump of the same scene (same draw order), which names each draw's textures and blend state."""
import collections, re, statistics as st, sys

KV = re.compile(r'(\w+)=([^\s]+)')
args = sys.argv[1:]
mind, size, top = 40, 'auto', 30
files = []
i = 0
while i < len(args):
    if args[i] == '--min-draws': mind = int(args[i + 1]); i += 2
    elif args[i] == '--size': size = args[i + 1]; i += 2
    elif args[i] == '--top': top = int(args[i + 1]); i += 2
    else: files.append(args[i]); i += 1

for f in files:
    passes = {}                      # (cb, pass) -> (draws, gpu us)
    draws = collections.defaultdict(list)   # (cb, pass) -> [(idx, gpu, fsw, area, prog)]
    for l in open(f, errors='replace'):
        if l.startswith('P '):
            p = l.split(); kv = dict(KV.findall(l))
            if (p[4] == size if size != 'auto' else p[4] in ('1125x2436', '1080x2340')) and int(kv['draws']) >= mind:
                passes[(int(p[1]), int(p[2]))] = (int(kv['draws']), float(kv['gpu']))
        elif l.startswith('D '):
            p = l.split(); kv = dict(KV.findall(l))
            draws[(int(p[1]), int(kv['pass']))].append((int(p[2]), float(kv['gpu']), kv['fsw'], kv['area'], p[-1]))
    per = collections.defaultdict(list)
    shape = collections.defaultdict(collections.Counter)
    tot = []
    for k, (nd, g) in passes.items():
        ds = draws.get(k, [])
        if not ds or any(d[1] < 0 for d in ds):
            continue
        tot.append(g)
        for j, (idx, gu, fsw, area, prog) in enumerate(ds):
            per[j].append(gu)
            shape[j][(fsw, area, prog.split('+')[-1])] += 1
    if not tot:
        print(f'{f}: no stamped pass of {size} with >= {mind} draws'); continue
    T = st.median(tot)
    print(f'== {f.split("/")[-1]}: {len(tot)} passes, pass GPU median {T/1000:.2f} ms (sum of draw stamps below)')
    rows = []
    for j, v in per.items():
        v = sorted(v)
        (fsw, area, fs), n = shape[j].most_common(1)[0]
        rows.append((j, len(v), st.median(v), v[int(.9 * (len(v) - 1))], fsw, area, fs))
    s = sum(r[2] for r in rows)
    print(f'   sum of draw medians {s/1000:.2f} ms')
    for r in sorted(rows, key=lambda r: -r[2])[:top]:
        print(f'   D{r[0]:3d} n {r[1]:4d}  med {r[2]/1000:6.3f} ms  p90 {r[3]/1000:6.3f}  {100*r[2]/T:5.1f}%  fsw {r[4]:>3s}  area {r[5]}  {r[6]}')
