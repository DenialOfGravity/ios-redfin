#!/usr/bin/env python3
"""logdigest.py FILE [options]: a short digest of a big log, so an agent reads ~30 lines instead of thousands.

Lines that differ only in numbers, addresses or timestamps are one group, shown once with a count and the time span.
Kernel-log style lines ("[12345.678] ...") are sorted by timestamp first (the klog ring is dumped wrapped), and a
line without a timestamp belongs to the line before it.

  --last S        only the last S seconds (by the log's own timestamps; needs [ts] lines)
  --after RE      only what comes after the LAST line matching RE (e.g. a test's start marker)
  --grep RE       only lines matching RE (case-insensitive)
  --lines N       no digest: print the last N lines of the (sorted, filtered) log, each cut to 240 chars
  --max N         digest length, default 30 lines
Output always ends with the full file's path, so a reader can go deeper with --grep/--after/--lines.
"""
import argparse, collections, re, sys

TS = re.compile(r'^\[\s*(\d+\.\d+)\]\s?')
IMPORTANT = re.compile(r'panic|crash|watchdog|stall|hang|fail|error|assert|fault|abort|timeout|timed out|refused|'
                       r'denied|bad |corrupt|overflow|underflow|fallback|tripped|exception|killed|jetsam|reset', re.I)
ZERO = re.compile(r'\b([a-z_ -]{3,20}?)\s*[:=]?\s*\(?0\b(?![.x])', re.I)   # "timeout 0", "failed 0": counters, not events


def important(body):
    return bool(IMPORTANT.search(ZERO.sub(' ', body)))


NORM = [(re.compile(r'0x[0-9a-fA-F]+'), '0x#'), (re.compile(r'\b[0-9a-fA-F]{8,}\b'), '#h'),
        (re.compile(r'\d+(\.\d+)?'), '#'), (re.compile(r'\s+'), ' ')]


def norm(s):
    for r, t in NORM:
        s = r.sub(t, s)
    return s.strip()[:160]


def main():
    ap = argparse.ArgumentParser(add_help=False)
    ap.add_argument('file'); ap.add_argument('--last', type=float); ap.add_argument('--after')
    ap.add_argument('--grep'); ap.add_argument('--lines', type=int); ap.add_argument('--max', type=int, default=30)
    ap.add_argument('--label', default=None); ap.add_argument('-h', '--help', action='store_true')
    a = ap.parse_args()
    if a.help:
        print(__doc__); return 0
    try:
        raw = open(a.file, errors='replace').read().splitlines()
    except OSError as e:
        print(f'digest: {e}'); return 1
    # records: (ts or None, original index, text)
    recs, last_ts, n_ts = [], None, 0
    for i, l in enumerate(raw):
        if not l.strip():
            continue
        m = TS.match(l)
        if m:
            last_ts = float(m.group(1)); n_ts += 1
            recs.append((last_ts, i, l))
        else:
            recs.append((last_ts, i, l))
    timed = n_ts > len(recs) * 0.5
    if timed:
        recs.sort(key=lambda r: (r[0] if r[0] is not None else -1, r[1]))
    total = len(recs)
    if a.last is not None and timed:
        top = max(r[0] for r in recs if r[0] is not None)
        recs = [r for r in recs if r[0] is not None and r[0] >= top - a.last]
    if a.after:
        rx = re.compile(a.after)
        idx = max((k for k, r in enumerate(recs) if rx.search(r[2])), default=None)
        if idx is None:
            print(f'digest: /{a.after}/ not found in {a.file}'); return 1
        recs = recs[idx:]
    if a.grep:
        rx = re.compile(a.grep, re.I)
        recs = [r for r in recs if rx.search(r[2])]
    label = a.label or a.file
    if a.lines:
        for r in recs[-a.lines:]:
            print(r[2][:240])
        print(f'({len(recs)} of {total} lines matched; full: {label})')
        return 0
    groups = collections.OrderedDict()
    for ts, i, l in recs:
        body = TS.sub('', l)
        k = norm(body)
        g = groups.get(k)
        if g is None:
            groups[k] = g = {'n': 0, 'first': ts, 'last': ts, 'sample': body, 'imp': important(body)}
        g['n'] += 1; g['last'] = ts; g['sample'] = body
    span = ''
    if timed and recs:
        t = [r[0] for r in recs if r[0] is not None]
        if t:
            span = f', t {min(t):.1f}..{max(t):.1f} s'
    imp = [g for g in groups.values() if g['imp']]
    print(f'{label}: {len(recs)} lines (of {total}){span}, {len(groups)} distinct, {sum(g["n"] for g in imp)} '
          f'in {len(imp)} important groups')

    def show(g):
        when = f' @{g["first"]:.1f}' + (f'..{g["last"]:.1f}' if g['n'] > 1 and g['last'] != g['first'] else '') \
            if g['first'] is not None else ''
        return f'  {g["n"]:>5}x{when}  {g["sample"][:150]}'

    budget = max(a.max - 3, 6)
    shown = set()
    out = []
    if imp:
        out.append('important (most frequent first):')
        for g in sorted(imp, key=lambda g: -g['n'])[:budget // 2]:
            out.append(show(g)); shown.add(id(g))
    rest = [g for g in groups.values() if id(g) not in shown]
    left = budget - len(out)
    if rest and left > 2:
        out.append('most repeated:')
        top = sorted(rest, key=lambda g: -g['n'])[:max((left - 1) // 2, 1)]
        for g in top:
            out.append(show(g)); shown.add(id(g))
        rare = [g for g in rest if id(g) not in shown and g['n'] <= 2]
        left = budget - len(out)
        if rare and left > 1:
            out.append('newest one-offs:')
            for g in rare[-(left - 1):]:
                out.append(show(g))
    print('\n'.join(out))
    print(f'full: {label}  (narrow: --grep RE, --after RE, --last S, --lines N)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
