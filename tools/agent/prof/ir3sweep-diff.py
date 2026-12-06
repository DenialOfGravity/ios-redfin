#!/usr/bin/env python3
"""ir3sweep-diff.py (GPU-09) BASE.tsv NEW.tsv [--all]: compare two `ir3sweep.sh --tsv` runs.
Highlights regressions/improvements in ir3 instructions, register pressure, max waves, spills, and compile status."""
import csv, sys

def load(path):
    rows = {}
    with open(path, newline='') as f:
        for r in csv.DictReader(f, delimiter='\t'):
            rows[(r['stage'], r['name'])] = r
    return rows

if len(sys.argv) < 3:
    sys.exit(__doc__)

show_all = '--all' in sys.argv[3:]
a = load(sys.argv[1])
b = load(sys.argv[2])
keys = sorted(set(a) | set(b))

changed = 0
status_chg = 0
d_instrs = 0
d_spills = 0

print(f"{'stg':4s} {'name':44s} {'instrs':>13s} {'freg':>9s} {'hreg':>9s} {'wave':>9s} {'spill':>9s} {'status'}")
for k in keys:
    ra, rb = a.get(k), b.get(k)
    if not ra or not rb:
        print(f"{k[0]:4s} {k[1][:44]:44s} {'(added)' if not ra else '(removed)'}")
        changed += 1
        continue
    if ra['status'] != rb['status']:
        print(f"{k[0]:4s} {k[1][:44]:44s} {'-':>13s} {'-':>9s} {'-':>9s} {'-':>9s} {'-':>9s} {ra['status']}->{rb['status']}")
        status_chg += 1
        changed += 1
        continue
    if ra['status'] != 'ok':
        continue
    ia, ib = int(ra['instrs']), int(rb['instrs'])
    fa, fb = int(ra['full_regs']), int(rb['full_regs'])
    ha, hb = int(ra['half_regs']), int(rb['half_regs'])
    wa, wb = int(ra['max_waves']), int(rb['max_waves'])
    sa, sb = int(ra['spills']), int(rb['spills'])
    d_instrs += (ib - ia)
    d_spills += (sb - sa)
    if show_all or (ia, fa, ha, wa, sa) != (ib, fb, hb, wb, sb):
        def fmt(x, y):
            return f"{x}->{y}" if x != y else f"{x}"
        print(f"{k[0]:4s} {k[1][:44]:44s} {fmt(ia,ib):>13s} {fmt(fa,fb):>9s} {fmt(ha,hb):>9s} {fmt(wa,wb):>9s} {fmt(sa,sb):>9s} ok")
        changed += 1

print(f"# diff: {changed} shaders changed ({status_chg} status), net instrs {d_instrs:+d}, net spills {d_spills:+d}")
