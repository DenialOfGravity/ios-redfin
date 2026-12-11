#!/usr/bin/env python3
"""frame-causes.py DIR: why frames slipped (>= 2 vsyncs) during gesture animations (GPU-28).

  DIR: a pa session folder (manifest.json + chunks/, session.json) or any folder with *.swtr whose session-analyse.py
  output (session.json) is in DIR or DIR/session/ (replay-bench.py --trace runs). Writes DIR/frame-causes.json.

Uses session-analyse.py's own reader (G / scan_chunk / Ana). For each on-screen frame inside a gesture's animation
window (session.json gestures: t .. t + max(anim_ms, dur_ms)), compares frames that hit 1 vsync with those that took 2+:
  gpu      backboardd GPU ms for the frame (fence stamps of the display thread's submits since its previous SwapEnd)
  rcpu     backboardd display-thread on-CPU ms between the previous SwapEnd and this one
  rrun     the display thread runnable (waiting for a CPU) in that window, ms
  commit   did the front app commit a layer tree in (previous frame - 1 vsync, this frame]?
Each slipped frame gets the first matching cause (budget = 0.95 vsync): GPU over budget; backboardd render CPU over
budget; the app did not commit in time; the display thread waited > 3 ms for a CPU; CPU + GPU together over budget (the
render server's CPU and GPU work ran one after the other); else unattributed.
First use: gpu28-manual (2026-12-11): 38 % GPU, 29 % CPU + GPU serial, 11 % app, 21 % unattributed.
"""
import bisect, collections, glob, importlib.util, json, os, statistics, sys

TOOLS = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location('sa', os.path.join(TOOLS, 'session-analyse.py'))
sa = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sa)

if len(sys.argv) != 2 or sys.argv[1].startswith('-'):
    sys.exit(__doc__)
d = sys.argv[1]
if os.path.exists(os.path.join(d, 'manifest.json')):
    m = json.load(open(os.path.join(d, 'manifest.json')))
    files = [os.path.join(d, c['file']) for c in m['chunks']]
else:
    files = sorted(glob.glob(os.path.join(d, 'chunks', '*.swtr'))) or sorted(glob.glob(os.path.join(d, '*.swtr')))
sj = next((p for p in (os.path.join(d, 'session.json'), os.path.join(d, 'session', 'session.json'))
           if os.path.exists(p)), None)
if not files or not sj:
    sys.exit(f'{d}: needs *.swtr and a session-analyse.py session.json (in it or in its session/ folder)')
g = sa.G()
carry = None
for f in files:
    carry = sa.scan_chunk(f, g, lambda s: None, carry)
if carry is not None:
    sa.flush_carry(carry, g)


class A:
    gap_ms, resp_ms, launch_ms, worst = 50, 100, 600, 15


ana = sa.Ana(g, [], A)
per = ana.period
F = ana.frames
sess = json.load(open(sj))
wins = []
for gg in sess['gestures']:
    a = ana.t0 + gg['t']
    b = a + max(gg.get('anim_ms') or 0, gg.get('dur_ms') or 0) / 1000
    wins.append((a, b, gg['app'], gg['n']))
wins.sort()

rows = []
for i in range(1, len(F)):
    t = F[i]
    w = [x for x in wins if x[0] <= t <= x[1]]
    if not w:
        continue
    if ana.in_gap(F[i - 1], t):
        continue
    iv = t - F[i - 1]
    vs = max(1, round(iv / per))
    gpu = ana.frame_gpu(i)
    se = ana.swapend.get(ana.frame_swap[i])
    rcpu = rrun = None
    if se is not None:
        j = bisect.bisect_left(ana.se_times, se)
        lo = ana.se_times[j - 1] if j > 0 else se - per
        tid = ana.disp_at(se)
        if tid is not None:
            st = ana.thread_state(tid, lo, se)
            rcpu, rrun = st['on_ms'], st['runnable_ms']
    pid = ana.front(F[i - 1] - per, t)
    cm = ana.commits.get(pid, []) if pid is not None else []
    k = bisect.bisect_right(cm, F[i - 1] - per)
    committed = k < len(cm) and cm[k] <= t
    rows.append(dict(i=i, t=t - ana.t0, vs=vs, iv=iv * 1000, gpu=gpu, rcpu=rcpu, rrun=rrun, commit=committed,
                     app=w[0][2], g=w[0][3]))


def q(v, p):
    v = sorted(x for x in v if x is not None)
    return v[min(len(v) - 1, int(p * len(v)))] if v else float('nan')


print(f'period {per*1000:.2f} ms; frames in gesture animations: {len(rows)}')
for name, sel in (('1 vsync', lambda r: r['vs'] == 1), ('2 vsyncs', lambda r: r['vs'] == 2),
                  ('3+ vsyncs', lambda r: r['vs'] >= 3)):
    s = [r for r in rows if sel(r)]
    if not s:
        continue
    print(f'\n{name}: n {len(s)}')
    for key in ('gpu', 'rcpu', 'rrun'):
        v = [r[key] for r in s]
        print(f'  {key:5s} p50 {q(v,.5):6.2f}  p90 {q(v,.9):6.2f}  p99 {q(v,.99):6.2f} ms   (n {sum(x is not None for x in v)})')
    print(f'  app committed in window: {sum(r["commit"] for r in s)}/{len(s)}')

budget = per * 1000 * 0.95
cls = collections.Counter()
byapp = collections.defaultdict(collections.Counter)
for r in rows:
    if r['vs'] < 2:
        continue
    if r['gpu'] is not None and r['gpu'] > budget:
        c = 'GPU over budget (backboardd frame GPU > 1 vsync)'
    elif r['rcpu'] is not None and r['rcpu'] > budget:
        c = 'backboardd render CPU > 1 vsync'
    elif not r['commit']:
        c = 'app did not commit in time (app main thread)'
    elif r['rrun'] is not None and r['rrun'] > 3:
        c = 'backboardd display thread waiting for a CPU > 3 ms'
    elif r['gpu'] is not None and r['rcpu'] is not None and r['gpu'] + r['rcpu'] > budget:
        c = 'backboardd CPU + GPU together > 1 vsync (serial)'
    else:
        c = 'other / unattributed'
    cls[c] += 1
    byapp[r['app']][c] += 1
tot = sum(cls.values())
print(f'\nslipped frames (>= 2 vsyncs): {tot}')
for c, n in cls.most_common():
    print(f'  {n:5d} {100*n/tot:5.1f}%  {c}')
print('\nby app:')
for app, c in sorted(byapp.items(), key=lambda x: -sum(x[1].values())):
    print(f'  {app:14s} ' + ', '.join(f'{k.split(" (")[0]} {v}' for k, v in c.most_common()))

# GPU over budget: what does the GPU frame look like vs a normal frame (gpu distribution of all frames)
allg = [r['gpu'] for r in rows if r['gpu'] is not None]
over = sum(x > budget for x in allg)
print(f'\nall animated frames with GPU stamps: {len(allg)}, GPU > {budget:.1f} ms: {over} ({100*over/max(1,len(allg)):.1f}%)')
json.dump(rows, open(os.path.join(d, 'frame-causes.json'), 'w'))
