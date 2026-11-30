#!/usr/bin/env python3
"""sweet-cpu.py TRACE.swtr [--from MS --to MS] [--procs SpringBoard,backboardd] [--top N]

CPU-side view of a sweettrace: where each CPU's time goes (thread / idle / interrupts), which cores the UI threads
run on, how long they wait runnable before getting a core, how often they're preempted and by whom, and what
kernel_task's threads and interrupts cost. Reuses sweet-trace.py's file reader.
"""
import argparse
import collections
import importlib.util
import os
import statistics

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location('st', os.path.join(here, 'sweet-trace.py'))
st = importlib.util.module_from_spec(spec)
spec.loader.exec_module(st)


def pct(v, q):
    if not v:
        return 0.0
    v = sorted(v)
    return v[min(len(v) - 1, int(q * len(v)))]


def sstat(v):
    if not v:
        return 'n 0'
    return f'n {len(v):5d} med {pct(v, .5):6.2f} p90 {pct(v, .9):6.2f} p99 {pct(v, .99):6.2f} max {max(v):6.2f}'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('trace')
    ap.add_argument('--from', dest='t_from', type=float)
    ap.add_argument('--to', dest='t_to', type=float)
    ap.add_argument('--procs', default='SpringBoard,backboardd')
    ap.add_argument('--top', type=int, default=25)
    a = ap.parse_args()

    T = st.Trace(a.trace)
    k = T.numer / T.denom / 1e6            # abs -> ms
    lo = T.start_abs + (a.t_from / k if a.t_from is not None else 0)
    hi = T.start_abs + (a.t_to / k if a.t_to is not None else (T.end_abs - T.start_abs))
    span = (hi - lo) * k
    thr = T.threads
    names = {}

    def tn(t):
        x = thr.get(t)
        if not x:
            return f'tid{t}'
        nm = names.get(t) or x[2]
        return f'{x[1]}[{x[0]}]/{nm or t}'

    def proc(t):
        x = thr.get(t)
        return x[1] if x else '?'

    cur = {}                      # cpu -> (tid, since)
    run_cpu = collections.defaultdict(lambda: collections.defaultdict(float))   # tid -> cpu -> ms
    intr_t = collections.defaultdict(float)       # cpu -> ms in interrupts
    intr_n = collections.defaultdict(int)
    intr_open = {}
    intr_vec = collections.Counter()
    intr_vec_t = collections.defaultdict(float)
    mk = {}                       # tid -> abs made runnable
    rlat = collections.defaultdict(list)          # tid -> runnable->on-cpu ms
    rlat_cpu = collections.defaultdict(list)      # tid -> (lat, cpu)
    preempt = collections.defaultdict(collections.Counter)   # victim tid -> preemptor proc
    preempt_n = collections.Counter()
    waits = collections.defaultdict(list)         # tid -> wait-before-run when preempted (still runnable)
    migr = collections.Counter()
    lastcpu = {}
    idle_tids = set()
    pending_preempted = {}        # tid -> abs it was switched out while runnable
    sched_ev = 0
    bursts = collections.defaultdict(list)      # tid -> [[silver ms, big ms, start abs]]
    seg = {}
    blockers = collections.defaultdict(collections.Counter)                                      # tid -> (cpu, on abs)

    for e in T.events:
        ts, a1, a2, a3, a4, tid, dbg, cpu, _ = e
        cid = dbg & ~3
        fn = dbg & 3
        if cid == st.TRACE_STRING_GLOBAL:
            continue
        if ts < lo or ts > hi:
            continue
        if cid == st.MACH_SCHED or cid == st.MACH_STACK_HANDOFF:
            sched_ev += 1
            new = a2
            old_t, since = cur.get(cpu, (tid, lo))
            if old_t != new:
                run_cpu[old_t][cpu] += (ts - since) * k
                if old_t in bursts and bursts[old_t]:
                    b = bursts[old_t][-1]
                    b[0 if cpu < 6 else 1] += (ts - since) * k
                # a1 = reason bits on XNU (AST_PREEMPT 0x1, etc.); old thread state unknown here: treat the switch
                # as a preemption if the old thread is made runnable again with no wake (handled via mk)
                if (a1 & 0x1) and old_t not in idle_tids:
                    preempt[old_t][proc(new) if new in thr else str(new)] += 1
                    preempt_n[old_t] += 1
                    pending_preempted[old_t] = ts
                if new in mk:
                    if cpu < 6:
                        held = []
                        for bc in (6, 7):
                            bt = cur.get(bc, (None, 0))[0]
                            held.append('idle' if bt is None or bt in idle_tids else tn(bt))
                        blockers[new][' + '.join(sorted(held))] += 1
                    bursts[new].append([0.0, 0.0, ts])
                    lat = (ts - mk.pop(new)) * k
                    rlat[new].append(lat)
                    rlat_cpu[new].append((lat, cpu))
                elif new in pending_preempted:
                    waits[new].append((ts - pending_preempted.pop(new)) * k)
                if new in lastcpu and lastcpu[new] != cpu:
                    migr[new] += 1
                lastcpu[new] = cpu
                cur[cpu] = (new, ts)
        elif cid == st.MACH_MAKERUNNABLE:
            mk[a1] = ts
            pending_preempted.pop(a1, None)
        elif cid == st.MACH_IDLE:
            idle_tids.add(tid)
        elif cid == st.INTR:
            if fn == 1:
                intr_open[cpu] = (ts, a1)
            elif fn == 2 and cpu in intr_open:
                s, vec = intr_open.pop(cpu)
                d = (ts - s) * k
                intr_t[cpu] += d
                intr_n[cpu] += 1
                intr_vec[vec] += 1
                intr_vec_t[vec] += d
    for cpu, (t, since) in cur.items():
        run_cpu[t][cpu] += (hi - since) * k

    ncpu = T.ncpu
    print(f'{a.trace}: window {span:.0f} ms, {ncpu} CPUs, {sched_ev} context switches '
          f'({sched_ev / span * 1000:.0f}/s); idle threads seen: {len(idle_tids)}')

    # idle detection: kernel_task threads named idle*, or tids that emitted MACH_IDLE
    def is_idle(t):
        if t in idle_tids:
            return True
        x = thr.get(t)
        return bool(x and x[0] == 0 and 'idle' in (x[2] or '').lower())

    print('\n== per CPU: busy %, interrupts, top threads (ms) ==')
    for c in range(ncpu):
        tot = collections.Counter()
        for t, m in run_cpu.items():
            if c in m:
                tot[t] = m[c]
        busy = sum(v for t, v in tot.items() if not is_idle(t))
        top = ', '.join(f'{tn(t)} {v:.0f}' for t, v in tot.most_common(8) if not is_idle(t))
        print(f'cpu{c}: busy {busy / span * 100:5.1f}%  irq {intr_n[c] / span * 1000:6.0f}/s '
              f'{intr_t[c] / span * 100:4.1f}%  | {top}')

    print('\n== interrupt vectors (count/s, total ms) ==')
    for v, n in intr_vec.most_common(10):
        print(f'  vec 0x{v:x}: {n / span * 1000:7.0f}/s  {intr_vec_t[v]:7.1f} ms  mean {intr_vec_t[v] / n * 1000:.1f} us')

    print('\n== top threads by CPU (ms over the window; per-cpu split) ==')
    tot = {t: sum(m.values()) for t, m in run_cpu.items() if not is_idle(t)}
    for t, v in sorted(tot.items(), key=lambda x: -x[1])[:a.top]:
        split = ' '.join(f'c{c}:{run_cpu[t][c]:.0f}' for c in sorted(run_cpu[t]) if run_cpu[t][c] >= 1)
        print(f'  {v:8.1f} ms {v / span * 100:5.1f}%  {tn(t):48s} {split}')

    print('\n== kernel_task by thread ==')
    kt = collections.Counter({t: v for t, v in tot.items() if thr.get(t, [None])[0] == 0})
    print(f'  total {sum(kt.values()):.0f} ms ({sum(kt.values()) / span * 100:.1f}% of one core)')
    for t, v in kt.most_common(12):
        print(f'  {v:8.1f} ms  {tn(t)}  wakes-to-run {sstat(rlat.get(t, []))}')

    want = set(a.procs.split(','))
    print(f'\n== UI threads ({", ".join(sorted(want))}): cores, runnable latency (ms), preemption ==')
    rows = [(t, v) for t, v in tot.items() if proc(t) in want and v >= 20]
    for t, v in sorted(rows, key=lambda x: -x[1]):
        m = run_cpu[t]
        silver = sum(m[c] for c in m if c < 6)
        big = sum(m[c] for c in m if c >= 6)
        print(f'  {tn(t)}: {v:.0f} ms, on c0-5 {silver / v * 100:.0f}% / c6-7 {big / v * 100:.0f}%, '
              f'{migr[t]} migrations, preempted {preempt_n[t]}x by {dict(preempt[t].most_common(4))}')
        print(f'      runnable->run after a wake: {sstat(rlat.get(t, []))}')
        if waits.get(t):
            print(f'      preempted->back on cpu:     {sstat(waits[t])}')
        bs = bursts.get(t, [])
        sil = [b[0] for b in bs if b[0] > 0.05 and b[1] < 0.01 * (b[0] + b[1])]
        big = [b[1] for b in bs if b[1] > 0.05 and b[0] < 0.01 * (b[0] + b[1])]
        mix = [b[0] + b[1] for b in bs if b[0] > 0.05 and b[1] > 0.05]
        print(f'      wake->block bursts (ms of CPU) all-silver {sstat(sil)}')
        print(f'                                     all-big    {sstat(big)}')
        print(f'                                     mixed      {sstat(mix)}')
        allb = [(b[0] + b[1], b[0] / max(1e-9, b[0] + b[1])) for b in bs]
        over = [x for x in allb if x[0] > 11.1]
        if over:
            print(f'      bursts > 1 vsync (11.1 ms): {len(over)}, CPU share on little cores in them: '
                  f'{sum(x[0] * x[1] for x in over) / sum(x[0] for x in over) * 100:.0f}%; '
                  f'mostly-big (>90% big) {sum(1 for x in over if x[1] < 0.1)}')
        if blockers.get(t):
            bl = blockers[t]
            tot_b = sum(bl.values())
            anyidle = sum(v for k2, v in bl.items() if 'idle' in k2)
            print(f'      woke onto a little core {tot_b}x; a big core was idle in {anyidle} ({anyidle / tot_b * 100:.0f}%); '
                  f'CPU6+CPU7 ran: {dict(bl.most_common(6))}')
        late = [x for x in rlat_cpu.get(t, []) if x[0] > 2]
        if late:
            print(f'      wakes waiting >2 ms: {len(late)}, got cpu: {dict(collections.Counter(c for _, c in late))}')


if __name__ == '__main__':
    main()
