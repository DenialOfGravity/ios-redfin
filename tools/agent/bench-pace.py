#!/usr/bin/env python3
"""bench-pace.py: frame consistency during interaction, from the kernel's per-frame pacing ring (xnu 1114/1118,
kern.sweet_pace_trace 13 + kern.sweet_pace_dump=1 after each phase; redfin-fpsbench.sh v4 does both).

  bench-pace.py KLOG RUN [--tsv FILE] [--hz 90]   per phase of one fpsbench run; appends one row per phase to FILE
  bench-pace.py --summary TSV LABEL [LABEL ...]   the rows of each LABEL pooled (counts summed over its runs), side by side

Why not fps: a static screen is supposed to refresh slowly, so frames per second over a phase mixes idle time into the
number. What matters is whether, while the user interacts or an animation runs, every frame lands on the next vsync.

Interaction frames ("active"), per frame in latch order (period = 1000/hz ms, gap = v * period):
  touching   finger down at SwapBegin, or the frame's gap began at most WIN ms after the last lift (WIN 1600 ms in
             every phase: on rsys02 the smooth frames of page snaps, flings and app open/close end by 1.5 s after the
             lift, p99; what CA draws later is the after-animation trickle -- clock, spinners, a few frames at 3-4
             vsyncs with < 1 ms of GPU -- and counting it as stutter made most 'client' hitches, GPU-02 2026-12-01)
  active     touching and (the previous frame was active, or v <= 8)
  start      touching, not active (the first frame after idle: its long gap is the time before the touch, not a hitch)
  settle     active, v >= 3, a 'client' gap (no poll, no swap at the skipped ticks) and < 1 ms of GPU: the end of an
             animation moving less than a pixel a frame, nothing new on screen; counted apart, not in the stats below
Per phase over active frames:
  on-time %  v == 1 (the frame came one vsync after the previous one)
  v2         v == 2 (one vsync missed)
  hitch      v >= 3 (two or more missed: visible stutter)       stall  v >= 6 (>= 55 ms at 90 Hz)
  worst      the longest active frame interval (ms);  p95 / p99 of the active frame intervals (ms)
  lost/s     ms of missed vsyncs per second of active time (sum (v - 1) * period / sum v * period * 1000)
  gpu>vs     % of active frames whose sub->gpudone exceeds one vsync (GPU-bound frames)
  gpu        sub->gpudone per active frame (the swapper's first GPU submit to the fence seen done: GPU time plus
             queueing behind earlier work), p50 / p95 / max ms
  causes     each hitch, first match (pace-k5.py's rules): ring (a tick where CA polled and the swap ring was full),
             thread (CA had a tick with nothing swapped and its swapping thread waited runnable / started late:
             scheduling), client (a tick with nothing swapped, the thread on time: CA / SpringBoard / the app had no
             frame ready), render (no skipped tick: this frame's own encode + GPU + latch took the time)
Frames whose four f1..f4 lines did not all reach the log are skipped and counted (incomplete); 'lost' from the dump
header is frames the ring overwrote before a dump.
"""
import collections
import re
import statistics
import sys

APP_PHASES = ('open', 'close', 'open2', 'close2', 'launch')
WIN_MS = 1600.0     # after the last lift (see the docstring)
SETUP = ('pre', 'unlock', 'home', 'idle', 'end')    # the bench's own setup gestures: in the TSV, not in the tables
PHASE_ORDER = ['unlock', 'pages', 'open', 'close', 'open2', 'settings', 'close2', 'launch', 'home', 'cc', 'idle']
TS = re.compile(r'^\[\s*([\d.]+)\]')
P = r'([\d.]+) id (\d+)'
F1 = re.compile(r'SWEET PACE: f1 ' + P + r' v (\d+) \| idle ([\d.]+) sub ([\d.]+) gate ([\d.]+) gpu ([\d.]+) '
                r'done->latch ([\d.]+) \(wait ([\d.]+) flip->latch ([\d.]+)\)')
F2 = re.compile(r'SWEET PACE: f2 ' + P + r' \| ticks (\d+) swap-gap busy (\d+) none (\d+) ok (\d+) pend (\d+) off (\d+) '
                r'polls (\d+)/(\d+) busy \| tick->begin ([\d.]+) on-core (\S+) wait ([\d.]+) cpu (\d+) cls (\d+) '
                r'pend-at-tick (\d+)')
F3 = re.compile(r'SWEET PACE: f3 ' + P + r' \| disp run ([\d.]+)/([\d.]+) wait ([\d.]+)/([\d.]+) \| rs run '
                r'([\d.]+)/([\d.]+) wait ([\d.]+)/([\d.]+) \| sb run ([\d.]+)/([\d.]+) wait ([\d.]+)/([\d.]+)')
F4 = re.compile(r'SWEET PACE: f4 ' + P + r' \| touch down (\d+) up (\d+) ev (\d+) n (\d+) \| ahead (\d+) subs (\d+)')
PARTS = [(F1, ['v', 'idle', 'sub', 'gate', 'gpu', 'dl', 'wait', 'fl']),
         (F2, ['ticks', 'busy', 'none', 'ok', 'pend', 'off', 'polls', 'pbusy', 'tb', 'oc', 'cw', 'cpu', 'cls', 'pat']),
         (F3, ['drb', 'drl', 'dwb', 'dwl', 'rrb', 'rrl', 'rwb', 'rwl', 'srb', 'srl', 'swb', 'swl']),
         (F4, ['down', 'up', 'ev', 'evn', 'ahead', 'subs'])]
NEED = [n for _, names in PARTS for n in names]
DUMP = re.compile(r'SWEET PACE: dump n (\d+) lost (\d+)')
COLS = ['run', 'label', 'phase', 'active', 'ontime_pct', 'v2', 'hitch', 'stall', 'worst_ms', 'p95_ms', 'p99_ms',
        'lost_ms_per_s', 'active_s', 'gpu_p50', 'gpu_p95', 'gpu_max', 'c_ring', 'c_thread', 'c_client', 'c_render',
        'starts', 'frames', 'incomplete', 'ring_lost', 'settle', 'gpu_over_pct']


def pct(xs, q):
    if not xs:
        return 0.0
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(round(q / 100.0 * (len(xs) - 1))))]


def cause(d):
    oc = 1e9 if d['oc'] == 'pre' else float(d['oc'])
    if d['busy'] > 0:
        return 'ring'
    if d['none'] > 0 and (d['cw'] > 2 or (d['oc'] != 'pre' and oc > 3) or d['dwb'] + d['dwl'] > 3):
        return 'thread'
    if d['none'] > 0:
        return 'client'
    return 'render'


def load(klog, run):
    L = open(klog, errors='replace').read().replace('\0', '').splitlines()
    s = [i for i, l in enumerate(L) if 'fpsbench-start ' + run in l]
    e = [i for i, l in enumerate(L) if 'fpsbench-end ' + run in l]
    if not s or not e:
        sys.exit('run markers not found: ' + run)
    lo = float(TS.match(L[s[-1]]).group(1))
    hi = float(TS.match(L[e[-1]]).group(1))
    marks, parts, lost = [], collections.defaultdict(dict), 0
    for l in L[s[-1]:]:
        m = TS.match(l)
        t = float(m.group(1)) if m else None
        m = re.search(r'SWEET PHASE: (\w+)', l)
        if m and t is not None and lo <= t <= hi:
            marks.append((t, m.group(1)))
        m = DUMP.search(l)
        if m:
            lost += int(m.group(2))
        for rx, names in PARTS:
            for m in rx.finditer(l):
                d = parts[(m.group(1), m.group(2))]
                d['t'] = float(m.group(1))
                for i, name in enumerate(names):
                    v = m.group(i + 3)
                    d[name] = v if name == 'oc' else float(v)
    frames, incomplete = [], 0
    for d in parts.values():
        if not lo <= d['t'] <= hi:
            continue
        if all(n in d for n in NEED):
            frames.append(d)
        else:
            incomplete += 1
    frames.sort(key=lambda d: d['t'])
    return marks, frames, incomplete, lost


def analyse(marks, frames, hz):
    period = 1000.0 / hz

    def phase(t):
        p = 'pre'
        for a, b in marks:
            if a <= t:
                p = b
        return p
    out = collections.OrderedDict()
    prev_active = False
    prev_phase = None
    for d in frames:
        ph = phase(d['t'])
        if ph != prev_phase:
            prev_active, prev_phase = False, ph     # a phase starts from its own first touch
        r = out.setdefault(ph, dict(frames=0, act=[], starts=0, settle=0))
        r['frames'] += 1
        v = int(d['v'])
        gap = v * period
        since_begin = d['sub'] + d['gate'] + d['gpu'] + d['dl']
        lift_at_start = d['up'] - (gap - since_begin)
        touching = d['down'] >= 1 or lift_at_start <= WIN_MS
        if touching and (prev_active or v <= 8):
            active = True
        else:
            active = False
            if touching:
                r['starts'] += 1
                prev_active = True          # the chain starts here; this frame's gap is the idle before the touch
                continue
        if active:
            if v >= 3 and d['gpu'] < 1.0 and cause(d) == 'client':
                r['settle'] += 1
            else:
                r['act'].append(d)
        prev_active = active
    res = collections.OrderedDict()
    for ph, r in out.items():
        a = r['act']
        vs = [int(d['v']) for d in a]
        ms = [v * period for v in vs]
        g = [d['gpu'] for d in a]
        hitches = [d for d in a if d['v'] >= 3]
        causes = collections.Counter(cause(d) for d in hitches)
        tot = sum(ms)
        res[ph] = dict(
            active=len(a), ontime_pct=100.0 * sum(1 for v in vs if v == 1) / len(a) if a else 0.0,
            v2=sum(1 for v in vs if v == 2), hitch=len(hitches), stall=sum(1 for v in vs if v >= 6),
            worst_ms=max(ms) if ms else 0.0, p95_ms=pct(ms, 95), p99_ms=pct(ms, 99),
            lost_ms_per_s=1000.0 * sum((v - 1) * period for v in vs) / tot if tot else 0.0, active_s=tot / 1000.0,
            gpu_p50=pct(g, 50), gpu_p95=pct(g, 95), gpu_max=max(g) if g else 0.0,
            c_ring=causes['ring'], c_thread=causes['thread'], c_client=causes['client'], c_render=causes['render'],
            starts=r['starts'], frames=r['frames'], settle=r['settle'],
            gpu_over_pct=100.0 * sum(1 for x in g if x > period) / len(a) if a else 0.0)
    return res


def fmt_row(ph, r):
    return (f"{ph:9s} {r['active']:6d} {r['ontime_pct']:6.1f}% {r['v2']:4d} {r['hitch']:5d} {r['stall']:5d} "
            f"{r['worst_ms']:7.1f} {r['p95_ms']:6.1f} {r['p99_ms']:6.1f} {r['lost_ms_per_s']:7.1f} "
            f"{r['gpu_over_pct']:5.1f}% {r['gpu_p50']:5.1f}/{r['gpu_p95']:5.1f}/{r['gpu_max']:5.1f}  "
            f"ring {r['c_ring']} thread {r['c_thread']} client {r['c_client']} render {r['c_render']}")


HEAD = ("phase     active on-time   v2 hitch stall worst_ms  p95ms  p99ms  lost/s gpu>vs  gpu p50/p95/max   "
        "hitch causes")


def order(phases):
    return sorted(phases, key=lambda p: PHASE_ORDER.index(p) if p in PHASE_ORDER else 99)


def run_mode(argv):
    klog, run = argv[0], argv[1]
    tsv = None
    hz = 90.0
    i = 2
    while i < len(argv):
        if argv[i] == '--tsv':
            tsv, i = argv[i + 1], i + 2
        elif argv[i] == '--hz':
            hz, i = float(argv[i + 1]), i + 2
        else:
            sys.exit('unknown argument ' + argv[i])
    marks, frames, incomplete, lost = load(klog, run)
    if not frames:
        print(f"pace: no frames from the ring for {run} (kern.sweet_pace_trace 13 and a dump per phase needed)")
        return
    res = analyse(marks, frames, hz)
    label = run.rsplit('-', 1)[0]
    print(f"pace {run}: {len(frames)} frames, {incomplete} incomplete, ring lost {lost}; interaction frames only "
          f"(setup phases {', '.join(SETUP[1:])} in the TSV only)")
    print(HEAD)
    for ph in order(res):
        if ph in SETUP:
            continue
        print(fmt_row(ph, res[ph]))
    if tsv:
        import os
        new = not os.path.exists(tsv)
        if not new:     # columns are only ever appended: an older header gets the new names, its rows stay short
            lines = open(tsv).read().split('\n')
            if lines and lines[0] != '\t'.join(COLS):
                lines[0] = '\t'.join(COLS)
                open(tsv, 'w').write('\n'.join(lines))
        with open(tsv, 'a') as f:
            if new:
                f.write('\t'.join(COLS) + '\n')
            for ph in order(res):
                r = dict(res[ph], run=run, label=label, phase=ph, incomplete=incomplete, ring_lost=lost)
                f.write('\t'.join(f"{r[c]:.2f}" if isinstance(r[c], float) else str(r[c]) for c in COLS) + '\n')


def summary_mode(argv):
    tsv, labels = argv[0], argv[1:]
    lines = open(tsv).read().splitlines()
    head = lines[0].split('\t')
    rows = [dict(zip(head, l.split('\t'))) for l in lines[1:] if l.strip()]
    for label in labels:
        mine = [r for r in rows if r['label'] == label]
        runs = sorted({r['run'] for r in mine})
        print(f"{label}: {len(runs)} runs ({', '.join(x.rsplit('-', 1)[1] for x in runs)}); counts pooled over runs, "
              f"p95/p99 the median of the runs', worst the max")
        print(HEAD.replace('hitch causes', 'hitch causes   hitch/100'))
        by = collections.defaultdict(list)
        for r in mine:
            by[r['phase']].append(r)
        for ph in order(by):
            if ph in SETUP:
                continue
            rs = by[ph]
            n = sum(int(r['active']) for r in rs)
            if n == 0:
                continue
            f = lambda k: [float(r[k]) for r in rs]
            ontime = sum(float(r['ontime_pct']) * int(r['active']) for r in rs) / n
            act_s = sum(f('active_s'))
            lost = sum(float(r['lost_ms_per_s']) * float(r['active_s']) for r in rs) / act_s if act_s else 0.0
            agg = dict(active=n, ontime_pct=ontime, v2=sum(int(r['v2']) for r in rs),
                       hitch=sum(int(r['hitch']) for r in rs), stall=sum(int(r['stall']) for r in rs),
                       worst_ms=max(f('worst_ms')), p95_ms=statistics.median(f('p95_ms')),
                       p99_ms=statistics.median(f('p99_ms')), lost_ms_per_s=lost,
                       gpu_p50=statistics.median(f('gpu_p50')), gpu_p95=statistics.median(f('gpu_p95')),
                       gpu_max=max(f('gpu_max')), c_ring=sum(int(r['c_ring']) for r in rs),
                       c_thread=sum(int(r['c_thread']) for r in rs), c_client=sum(int(r['c_client']) for r in rs),
                       c_render=sum(int(r['c_render']) for r in rs),
                       gpu_over_pct=sum(float(r.get('gpu_over_pct') or 0) * int(r['active']) for r in rs) / n)
            print(fmt_row(ph, agg) + f"   {100.0 * agg['hitch'] / n:5.1f}")
        print()


def main():
    a = sys.argv[1:]
    if not a or a[0] in ('-h', '--help'):
        print(__doc__)
        return
    if a[0] == '--summary':
        summary_mode(a[1:])
    else:
        run_mode(a)


if __name__ == '__main__':
    main()
