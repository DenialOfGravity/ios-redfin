#!/usr/bin/env python3
"""hm-passes.py: per-pass / per-encoder GPU breakdown from hakios-metal's HM_PERF kdebug events in a sweettrace file.

  hm-passes.py TRACE.swtr [--proc backboardd] [--from MS] [--to MS] [--top N] [--cbs N] [--ctr overview|NAME,...]
               [--labels FILE] [--json OUT]

Events (class 0x21 subclass 0xA6, code << 2; phone/hmetal/upstream/include/hakios-metal/perf.hpp, src/command.cpp):
  HM_ENC  (1) a1 GPU start tick, a2 GPU end tick (CP_ALWAYS_ON 19.2 MHz; the end after a WFI), a3 kind<<56 | seq<<16 | i
              (kind 1 render 2 compute 3 blit), a4 FNV-1a 32 of the encoder label (0 none)
  HM_LABEL(2) a1 hash, a2..a4 first 24 bytes of the label (only the first time a process sees it)
  HM_CB   (3) a1/a2 the command buffer's GPU start/end ticks, a3 seq, a4 fence
  HM_PASS (4) a1 seq<<16 | enc, a2 gmem | bins<<8 | samples<<28, a3 w<<16 | h,
              a4 colours | depth<<8 | stencil<<9 | (load0 | store0<<2 | dload<<3 | dstore<<5) << 16
  HM_CTR  (6) a1 seq<<16 | enc, a2..a4 idx<<56 | delta (idx 0xff none); idx = position in kern.sweet_gpuperf_regs
  HM_CAL  (7) GPU tick / mach pairs
Note: with HM_PERF bit 1 every encoder ends with a wait for idle, so encoder times are serialised (no overlap) and the
sum per command buffer is a little higher than without HM_PERF.

Output: per-signature table (kind, size, load/store, label hash) with count per CB, mean/p50/p90 ms, share of GPU
time and counter-derived rates; the encoder sequence of the most common CB shapes; per-second totals.
"""
import argparse, collections, importlib.util, json, os, statistics, sys

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location('sweet_trace', os.path.join(HERE, 'sweet-trace.py'))
st = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(st)

HM = 0x21A6
KIND = {1: 'R', 2: 'C', 3: 'B'}
LOAD = {0: 'dontcare', 1: 'load', 2: 'clear', 3: '?'}
OVERVIEW = ['RBBM_ALWAYS', 'RBBM_STATUS', 'CP_BUSY', 'SP_BUSY', 'SP_ALU', 'SP_EFU', 'TP_L1_REQ', 'TP_L1_MISS',
            'UCHE_RD_CH0', 'UCHE_RD_CH1', 'UCHE_WR_REQ', 'LRZ_TOTAL', 'LRZ_VISIBLE']
TICK_MS = 1 / 19200.0


def pct(v, q):
    if not v:
        return float('nan')
    v = sorted(v)
    return v[min(len(v) - 1, int(q * len(v)))]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('trace')
    ap.add_argument('--proc', default='backboardd')
    ap.add_argument('--from', dest='t_from', type=float)
    ap.add_argument('--to', dest='t_to', type=float)
    ap.add_argument('--top', type=int, default=25)
    ap.add_argument('--cbs', type=int, default=3, help='CB shapes to print in full')
    ap.add_argument('--ctr', default='overview')
    ap.add_argument('--labels', help='file of candidate label strings (one per line) to reverse the FNV hashes')
    ap.add_argument('--json')
    a = ap.parse_args()
    ctrn = OVERVIEW if a.ctr == 'overview' else a.ctr.split(',')

    T = st.Trace(a.trace)
    lo = T.start_abs + T.abs_of_ns(a.t_from * 1e6) if a.t_from is not None else 0
    hi = T.start_abs + T.abs_of_ns(a.t_to * 1e6) if a.t_to is not None else 1 << 64
    labels = {}
    if a.labels:
        for ln in open(a.labels, encoding='utf-8', errors='replace'):
            s = ln.rstrip('\n')
            if s:
                h = 2166136261
                for b in s.encode():
                    h = ((h ^ b) * 16777619) & 0xffffffff
                labels.setdefault(h, s)
    encs = {}          # (pid, seq, i) -> dict
    cbs = {}           # (pid, seq) -> dict
    for ts, a1, a2, a3, a4, tid, dbg, cpu, _ in T.events:
        if (dbg >> 16) != HM or ts < lo or ts > hi:
            continue
        th = T.threads.get(tid)
        if th is None or th[1] != a.proc:
            continue
        pid = th[0]
        c = (dbg >> 2) & 0x3fff
        if c == 1:
            seq, i = (a3 >> 16) & 0xffffffffff, a3 & 0xffff
            e = encs.setdefault((pid, seq, i), {})
            e.update(t=ts, s=a1, e=a2, kind=a3 >> 56, hash=a4, seq=seq, i=i)
        elif c == 2:
            b = b''.join(x.to_bytes(8, 'little') for x in (a2, a3, a4))
            labels[a1 & 0xffffffff] = b.split(b'\0', 1)[0].decode('utf-8', 'replace')
        elif c == 3:
            cbs[(pid, a3)] = dict(t=ts, s=a1, e=a2, fence=a4, seq=a3)
        elif c == 4:
            seq, i = a1 >> 16, a1 & 0xffff
            e = encs.setdefault((pid, seq, i), {})
            ls = (a4 >> 16) & 0xff
            e['pass'] = dict(gmem=a2 & 1, bins=(a2 >> 8) & 0xffff, samples=(a2 >> 28) & 0xf, w=(a3 >> 16) & 0xffff,
                             h=a3 & 0xffff, colors=a4 & 0xff, depth=(a4 >> 8) & 1, stencil=(a4 >> 9) & 1,
                             load=ls & 3, store=(ls >> 2) & 1, dload=(ls >> 3) & 3, dstore=(ls >> 5) & 1)
        elif c == 6:
            seq, i = a1 >> 16, a1 & 0xffff
            e = encs.setdefault((pid, seq, i), {})
            ct = e.setdefault('ctr', {})
            for v in (a2, a3, a4):
                n = v >> 56
                if n != 0xff:
                    ct[n] = v & ((1 << 56) - 1)
    E = [e for e in encs.values() if 's' in e and e['e'] >= e['s']]
    if not E:
        sys.exit('no HM_ENC events for ' + a.proc)
    span_ms = (max(e['t'] for e in E) - min(e['t'] for e in E)) * T.numer / T.denom / 1e6

    def lab(h):
        return labels.get(h, f'#{h:08x}' if h else '-')

    def sig(e):
        p = e.get('pass')
        k = KIND.get(e['kind'], '?')
        if p:
            mem = f"gmem{p['bins']}" if p['gmem'] else 'sys'
            d = f"+D{LOAD[p['dload']][0]}{'s' if p['dstore'] else ''}" if p['depth'] else ''
            return f"{k} {p['w']}x{p['h']} {mem} c{p['colors']} {LOAD[p['load']]}/{'store' if p['store'] else 'dc'}{d} {lab(e['hash'])}"
        return f"{k} {lab(e['hash'])}"

    bycb = collections.defaultdict(list)
    for e in E:
        bycb[e['seq']].append(e)
    ncb = len(bycb)
    tot = sum((e['e'] - e['s']) for e in E) * TICK_MS
    print(f"{a.trace}: {a.proc}: {len(E)} encoders in {ncb} command buffers over {span_ms:.0f} ms; "
          f"encoder GPU time {tot:.0f} ms ({tot / span_ms * 100:.0f}% of wall), {tot / ncb:.2f} ms per CB, "
          f"{len(E) / ncb:.1f} encoders per CB; labels known {len(labels)}")
    cbt = [(c['e'] - c['s']) * TICK_MS for c in cbs.values() if c['e'] > c['s']]
    if cbt:
        print(f"HM_CB GPU start->end per CB: n {len(cbt)} median {pct(cbt, .5):.2f} p90 {pct(cbt, .9):.2f} ms")
    # command buffers with GPU stamps but no Metal encoder: the core's own buffers (xr_decode / ycbcr_decode 'decode
    # buffers' submitted just before the frame's buffer, HM_XR_GPU / HM_YCBCR), invisible to the per-encoder table
    noenc = [(c['e'] - c['s']) * TICK_MS for c in cbs.values() if c['e'] > c['s'] and c['seq'] not in bycb]
    if noenc:
        print(f"CBs without encoders (core decode buffers?): n {len(noenc)} ({len(noenc) / max(1, ncb):.2f} per encoder CB), "
              f"GPU median {pct(noenc, .5):.2f} p90 {pct(noenc, .9):.2f} ms, total {sum(noenc):.0f} ms "
              f"({sum(noenc) / (sum(noenc) + tot) * 100:.0f}% of stamped GPU time)")

    groups = collections.defaultdict(list)
    for e in E:
        groups[sig(e)].append(e)
    print(f"\n{'signature':74s} {'n/CB':>5s} {'ms mean':>7s} {'p50':>6s} {'p90':>6s} {'%GPU':>5s} "
          f"{'MB rd':>6s} {'MB wr':>6s} {'GB/s':>5s} {'SPbsy%':>6s} {'ALU%':>5s} {'TPmiss%':>7s} {'pix/ms':>7s}")
    rows = []
    for k, v in sorted(groups.items(), key=lambda kv: -sum(x['e'] - x['s'] for x in kv[1])):
        d = [(x['e'] - x['s']) * TICK_MS for x in v]
        csum = collections.Counter()
        for x in v:
            for n, val in x.get('ctr', {}).items():
                csum[n] += val
        nm = {ctrn[n] if n < len(ctrn) else f'c{n}': val for n, val in csum.items()}
        rd = 32 * (nm.get('UCHE_RD_CH0', 0) + nm.get('UCHE_RD_CH1', 0)) / len(v) / 1e6
        wr = 32 * nm.get('UCHE_WR_REQ', 0) / len(v) / 1e6
        ms_ = sum(d) / len(d)
        gbs = (rd + wr) / ms_ if ms_ > 0 else 0
        alw = nm.get('RBBM_ALWAYS', 0)
        spb = 100 * nm.get('SP_BUSY', 0) / alw if alw else float('nan')
        alu = 100 * nm.get('SP_ALU', 0) / nm['SP_BUSY'] if nm.get('SP_BUSY') else float('nan')
        tpm = 100 * nm.get('TP_L1_MISS', 0) / nm['TP_L1_REQ'] if nm.get('TP_L1_REQ') else float('nan')
        p = v[0].get('pass')
        pixms = p['w'] * p['h'] / ms_ / 1e3 if p and ms_ > 0 else float('nan')   # kpix per ms
        share = sum(d) / tot * 100
        rows.append(dict(sig=k, n=len(v), per_cb=len(v) / ncb, mean=ms_, p50=pct(d, .5), p90=pct(d, .9), share=share,
                         mb_rd=rd, mb_wr=wr, sp_busy=spb, alu=alu, tp_miss=tpm, ctr=dict(nm)))
        if len(rows) <= a.top:
            print(f"{k[:74]:74s} {len(v) / ncb:5.2f} {ms_:7.3f} {pct(d, .5):6.3f} {pct(d, .9):6.3f} {share:5.1f} "
                  f"{rd:6.2f} {wr:6.2f} {gbs:5.2f} {spb:6.1f} {alu:5.1f} {tpm:7.1f} {pixms:7.0f}")
    # CB shapes: the sequence of signatures (sizes only) per CB, most common first
    shapes = collections.Counter()
    shape_ex = {}
    for seq, v in bycb.items():
        v.sort(key=lambda x: x['i'])
        key = tuple(sig(x) for x in v)
        shapes[key] += 1
        shape_ex.setdefault(key, []).append(v)
    print(f"\nCB shapes: {len(shapes)} distinct; top {a.cbs} (count, then encoders in order with median ms):")
    for key, n in shapes.most_common(a.cbs):
        ex = shape_ex[key]
        tt = [sum((x['e'] - x['s']) for x in v) * TICK_MS for v in ex]
        print(f"  {n}x  total median {pct(tt, .5):.2f} ms, {len(key)} encoders")
        for j, s in enumerate(key):
            d = [(v[j]['e'] - v[j]['s']) * TICK_MS for v in ex]
            print(f"     {j:2d} {pct(d, .5):7.3f}  {s}")
    # gaps: CB span (HM_CB) vs the encoders inside it; time before the first, between, after the last
    gb, gm, ga, sp, es = [], [], [], [], []
    gapsig = collections.defaultdict(list)
    for key, c in cbs.items():
        v = sorted(bycb.get(c['seq'], []), key=lambda x: x['i'])
        if not v or c['e'] <= c['s']:
            continue
        sp.append((c['e'] - c['s']) * TICK_MS)
        es.append(sum(x['e'] - x['s'] for x in v) * TICK_MS)
        gb.append((v[0]['s'] - c['s']) * TICK_MS)
        ga.append((c['e'] - v[-1]['e']) * TICK_MS)
        g = 0
        for x, y in zip(v, v[1:]):
            g += y['s'] - x['e']
            gapsig[sig(y)].append((y['s'] - x['e']) * TICK_MS)
        gm.append(g * TICK_MS)
    if sp:
        print(f"\nCBs with encoders: {len(sp)}; CB span median {pct(sp, .5):.2f} ms = encoders {pct(es, .5):.2f} + "
              f"before first {pct(gb, .5):.2f} + between {pct(gm, .5):.2f} + after last {pct(ga, .5):.2f} (medians)")
        print('  gap before an encoder, by its signature (top 8 by total):')
        for k, v in sorted(gapsig.items(), key=lambda kv: -sum(kv[1]))[:8]:
            print(f"    {sum(v) / len(sp):7.3f} ms/CB  mean {sum(v) / len(v):6.3f}  {k[:80]}")
    # size classes
    sz = collections.defaultdict(float)
    szn = collections.Counter()
    for e in E:
        p = e.get('pass')
        k = f"{KIND.get(e['kind'], '?')} {p['w']}x{p['h']}" if p else KIND.get(e['kind'], '?')
        sz[k] += (e['e'] - e['s']) * TICK_MS
        szn[k] += 1
    print('\nby kind and size (ms per CB, count per CB):')
    for k, v in sorted(sz.items(), key=lambda kv: -kv[1])[:15]:
        print(f"  {k:24s} {v / ncb:7.3f} ms  {szn[k] / ncb:5.2f}/CB")
    if a.json:
        json.dump(dict(trace=a.trace, ncb=ncb, encoders=len(E), ms_per_cb=tot / ncb, rows=rows), open(a.json, 'w'),
                  indent=1)


if __name__ == '__main__':
    main()
