#!/bin/bash
# perfrun.sh (GPU-04) "SEL" W.. -- set the GPU counter selection, run each hmbench workload (60 frames), print
# the counters' deltas per workload (named). Needs hmbench + hmbench.metallib in /var/local/scratch (pa files put).  e.g. perfrun.sh "RBBM:0,SP:0,SP:1,SP:6" W8 W10
export PA_ACTOR=${PA_ACTOR:-GPU-04/claude}
SEL=$1; shift
~/bin/pa mon gpuperf "$SEL" >/dev/null 2>&1
for w in "$@"; do
	out=$(~/bin/pa sh "/var/local/bin/sctl kern.sweet_gpuperf; cd /var/local/scratch && ${HMENV:-} ./hmbench --device hm --only $w --lib /var/local/scratch/hmbench.metallib --frames 60 2>&1 | grep -E '^RESULT  hm'; /var/local/bin/sctl kern.sweet_gpuperf" 2>&1)
	python3 - "$w" "$out" <<'EOF'
import sys, re, json
w, out = sys.argv[1], sys.argv[2]
g = json.load(open(__import__('os').path.expanduser('~/ios-redfin/tools/agent/sweetmon/a6xx-perfcntrs.json')))['groups']
lines = [l for l in out.splitlines() if l.startswith('kern.sweet_gpuperf')]
res = [l for l in out.splitlines() if l.startswith('RESULT')]
def parse(l):
    d = {}
    for m in re.finditer(r'(\w+):(\d+)@\d+=(\d+)', l): d[(m.group(1), m.group(2))] = int(m.group(3))
    d['aon'] = int(re.search(r'aon=(\d+)', l).group(1))
    return d
a, b = parse(lines[0]), parse(lines[1])
gpu = float(res[0].split()[9].split('/')[0]) if res else 0
cyc = None
row = []
for k in a:
    if k == 'aon': continue
    d = (b[k] - a[k]) & ((1 << 64) - 1)
    name = g[k[0]]['countables'].get(k[1], '?').replace('PERF_', '')
    row.append((name, d))
print(f'== {w}: gpu {gpu:.2f} ms/frame, 60 frames, aon {(b["aon"]-a["aon"])/19.2e6:.2f} s')
for n, d in row:
    print(f'   {n:34s} {d:14,d}  {d/60/1e3:10.1f} k/frame')
EOF
done
