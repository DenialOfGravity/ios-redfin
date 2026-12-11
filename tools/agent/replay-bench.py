#!/usr/bin/env python3
"""replay-bench.py LABEL --replay FILE [--runs N] [--trace] [--temp-max C] [--no-reset] [--hz 90]

A benchmark made of a real person's session (GPU-28): the touch stream recorded by `pa session` (touch-replay.py
extract) is played back sample for sample by the kernel (bsd/dev/sweet_usb.c "replay", from a priority-92 kernel
thread at each sample's own time), so every run repeats the same flings, swipes, taps and app launches at the same
speeds, and two variants (a HakiosMetal switch, a kernel branch) can be compared on what the owner actually does.

Per run (RUN = LABEL-HHMMSS):
  1. temperature gate: sweetmon's temp.max <= --temp-max (default 45 C; waits up to 180 s): a hot phone caps the CPUs;
  2. reset (unless --no-reset): display on, the session's orientation faked (`m rot N`: the live accelerometer is
     dropped, so how the phone lies does not matter; the replay's orientation rows take over), the apps the session
     cold-launched killed (psx -k), the apps it used warm launched (openapp), home twice -> SpringBoard home page 1,
     checked with `pa ui` (refuses to run elsewhere);
  3. the kernel's per-frame pacing ring on (kern.sweet_pace_trace 13), "fpsbench-start RUN", the replay uploaded and
     started; one phase per app segment of the session ("SWEET PHASE: homescreen|mobilesafari|spotify|..."), sent between
     gestures, and a ring dump at least every 15 s (the ring holds 2048 frames, ~23 s at 90 Hz) in the idle gaps;
     Popups: an alert the session answered (touch-replay.py marks the tap the session gave it as a prompt and leaves it
     out of the stream: such alerts come after an app's network start-up, at a different moment each run) is watched
     for with `pa ui` from 15 s before to 10 s after the session's answer, and the button under the session's tap is
     tapped as soon as it shows; an alert the session never had, seen 2 s into an app phase, is dismissed with its
     'no' button (Don't Allow, Not Now, Cancel, ...). Each goes to the run's popups.txt.
  4. after the replay: a last dump, the ring back to its value, "fpsbench-end RUN", the klog cut to the run
     (logs/replay-bench/RUN/klog.txt), bench-pace.py -> one row per phase in logs/replay-pace.tsv;
  5. fidelity: each app launch of the session (klog "exec NAME") matched in the run, in order, within 1.5 s of its
     time, and the replay's own timing ("late p50/p99/max": how late the kernel put samples out). At the first launch
     that does not happen (or an app launching when none is due) the run went somewhere else: a "SWEET PHASE: diverged"
     mark goes into the run's klog copy at the start of the segment before it, so the phases up to there still count
     and the rest is pooled apart as phase 'diverged' (logs/replay-bench.tsv: fidelity ok | diverged@Ns). Things the
     session's phone state decided (an alert answered then, an app's network content) are where replays fork.
  --trace: also a full sweettrace of the run (one file, no chunk gaps) -> session-analyse.py + frame-causes.py in the
     run folder (heavy: ~17 MB/s on the phone, ~3 GB for 3 min; for diagnosis, not for A/B numbers).
Compare variants: bench-pace.py --summary logs/replay-pace.tsv LABEL_A LABEL_B (counts pooled over the runs; run each
variant 3+ times, interleaved). Uses only `pa` for the phone (sh, key, ui, wake) and the kernel command port.
"""
import argparse, importlib.util, json, os, re, subprocess, sys, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
_s = importlib.util.spec_from_file_location('touch_replay', os.path.join(HERE, 'touch-replay.py'))
tr = importlib.util.module_from_spec(_s)
_s.loader.exec_module(tr)

P = os.environ.get('P') or sys.exit('replay-bench: $P not set (source tools/agent/pf-env.sh)')
PA = os.environ.get('PA_BIN', os.path.expanduser('~/bin/pa'))
HOME_APPS = {'SpringBoard', 'Spotlight'}
DUMP_EVERY_S = 15.0
IDLE_MIN_S = 0.9            # a dump (ssh + sctl, ~0.3-0.6 s) only in an idle gap at least this long


def pa(*args, timeout=60):
    r = subprocess.run([PA, *args], capture_output=True, text=True, timeout=timeout)
    return (r.stdout + r.stderr).strip()


def sh(cmd, timeout=30):
    return pa('sh', cmd, timeout=timeout)


def log(msg):
    print(f'[{time.strftime("%H:%M:%S")}] {msg}', flush=True)


def temp_max():
    try:
        d = json.load(open(os.path.join(P, 'logs', 'mon', 'now.json')))
        return d['temp']['max'] if time.time() - d['t'] < 30 else None
    except Exception:
        return None


ALERT_NEGATIVE = ('Don’t Allow', "Don't Allow", 'Not Now', 'Ask App Not to Track', 'Cancel', 'Close', 'Later',
                  'Dismiss', 'OK')


def ui_targets():
    out = pa('ui', '--json', timeout=30)
    try:
        return json.loads(out[out.index('{'):]).get('targets', [])
    except ValueError:
        return []


def alert_buttons(tg):
    """the buttons of a system alert on screen: only SpringBoard targets, few of them (the home screen has ~28)"""
    if not tg or {t.get('bundle') for t in tg} != {'com.apple.springboard'} or len(tg) > 8:
        return []
    return [t for t in tg if 'btn' in str(t.get('role', ''))]


def inside(t, x, y):
    f = t.get('frame') or [0, 0, 0, 0]
    return f[0] <= x <= f[0] + f[2] and f[1] <= y <= f[1] + f[3]


def down_spans(rows):
    """[(start s, end s)] while a replayed finger is down"""
    out, st = [], {}
    for t, f, d, x, y in rows:
        if f == tr.ORIENT_F:
            continue
        if d and f not in st:
            st[f] = t / 1e6
        elif not d and f in st:
            out.append((st.pop(f), t / 1e6))
    return out


def tap_between_gestures(spans, host_t0, x, y, limit_s=3.0):
    """tap (x, y) when no replayed finger is down within 150 ms (a second finger would make it a multi-touch)"""
    end = time.time() + limit_s
    while time.time() < end:
        now = time.time() - host_t0
        if not any(a - 0.15 <= now + 0.1 and now - 0.15 <= b for a, b in spans):
            break
        time.sleep(0.03)
    tr.send(f'tap {int(x)} {int(y)}')     # the kernel command port: no ssh / lock delay (pa tap took ~3 s)


def prompt_watch(h, spans, host_t0, stop, events):
    """the session's prompts (touch-replay.py: its tap left the stream): from 15 s before the session answered until
    10 s after, look for the alert and tap the button under the session's tap point when it shows"""
    for p in sorted(h.get('prompts', []), key=lambda p: p['t']):
        lo_t, hi_t = p['t'] - 15, p['t'] + 10
        while not stop.is_set():
            now = time.time() - host_t0
            if now > hi_t:
                events.append(f"prompt {p['g']} ({p['app']}): not seen by {hi_t:.0f} s")
                break
            if now < lo_t:
                time.sleep(min(1.0, lo_t - now))
                continue
            hit = next((b for b in alert_buttons(ui_targets()) if inside(b, p['x'], p['y'])), None)
            if hit:
                # answered when the session answered (its gestures meanwhile hit the alert, as they did then), or now
                # when the alert came later than that
                seen = now
                wait = host_t0 + p['t'] - time.time()
                if wait > 0:
                    time.sleep(wait)
                tap_between_gestures(spans, host_t0, hit['cx'], hit['cy'])
                events.append(f"prompt {p['g']} ({p['app']}): seen at {seen:.1f} s, \"{hit.get('label')}\" tapped at "
                              f"{time.time() - host_t0:.1f} s (the session answered at {p['t']:.1f} s)")
                break
            time.sleep(0.6)


def stray_alert(spans, host_t0, events, phase):
    """an alert the session did not have (checked 2 s into each app phase): dismissed with its 'no' button"""
    btns = alert_buttons(ui_targets())
    pick = next((b for name in ALERT_NEGATIVE for b in btns if b.get('label') == name), None)
    if pick:
        tap_between_gestures(spans, host_t0, pick['cx'], pick['cy'])
        events.append(f"stray alert in {phase}: \"{pick.get('label')}\" tapped at {time.time() - host_t0:.1f} s "
                      f"(buttons {[b.get('label') for b in btns]})")


def on_home_page1():
    """`pa ui --json`: SpringBoard's targets with the page slider at 'Page 1 of N' (the first call after a wake can
    see no AX elements yet: tried 3 times)"""
    what = 'no ui output'
    for _ in range(3):
        out = pa('ui', '--json', timeout=60)
        try:
            tg = json.loads(out[out.index('{'):]).get('targets', [])
        except ValueError:
            tg = []
        if tg:
            apps = {t.get('bundle', '') for t in tg}
            page = next((t.get('value') for t in tg if str(t.get('value') or '').startswith('Page ')), None)
            what = f'{",".join(sorted(apps))} {page or "(no page slider)"}'
            return apps == {'com.apple.springboard'} and bool(page) and page.startswith('Page 1 '), what
        time.sleep(1.5)
    return False, what


def first_orientation(h):
    o = (h.get('orientations') or '0:1').split()[0]
    return int(o.split(':')[1])


def reset(h):
    pa('wake', timeout=60)
    # the session's orientation from now on (the replay's first row takes over): App Store opened below must not
    # come up turned because the phone lies on its side; the live sensor is dropped while the fake holds
    tr.send('m secs 120')
    time.sleep(0.2)
    tr.send(f'm rot {first_orientation(h)}')
    time.sleep(0.5)
    kill = [x for x in h.get('kill', '-').split() if x != '-']
    warm = [x for x in h.get('warm', '-').split() if x != '-']
    for x in kill:
        sh(f'/var/local/bin/psx -k {x} 9')
    for x in warm:
        b = tr.BUNDLE.get(x)
        if b:
            sh(f'/var/local/bin/openapp {b}', timeout=45)
            time.sleep(2.5)
        else:
            log(f'warm app {x}: no bundle id known, left as it is')
    for _ in range(3):
        tr.send('key 3 100')
        time.sleep(1.2)
        tr.send('key 3 100')
        time.sleep(2.0)
        ok, what = on_home_page1()
        if ok:
            return True, what
        log(f'not on home page 1 yet ({what}): home again')
    return False, what


def phases(h, rows):
    """[(t_us, name)]: a phase mark before each app segment, placed in the idle time before its first gesture"""
    g = sorted(h['gestures'], key=lambda x: x['t_us'])
    if not g:
        return [(0, 'replay')]
    # 'homescreen', not 'home': bench-pace.py keeps 'home' for fpsbench's setup gestures and leaves it out of the table
    name = lambda x: 'homescreen' if x['app'] in HOME_APPS else re.sub(r'\W', '', x['app'].lower())
    out, prev_end = [], None
    for x in g:
        n = name(x)
        if out and out[-1][1] == n:
            prev_end = max(prev_end, x['t_us'] + x['dur_ms'] * 1000)
            continue
        if prev_end is None:
            t = max(0, x['t_us'] - 200_000)
        else:
            t = max(prev_end + 50_000, min((prev_end + x['t_us']) // 2, x['t_us'] - 150_000))
        out.append((t, n))
        prev_end = x['t_us'] + x['dur_ms'] * 1000
    return out


def dump_times(rows, span_us):
    """ring dumps: at most DUMP_EVERY_S apart, each in the longest idle gap (no finger down) of its window"""
    idle, down_since, last = [], None, 0
    for t, f, d, x, y in rows:
        if f == tr.ORIENT_F:
            continue
        if d and down_since is None:
            if t - last > IDLE_MIN_S * 1e6:
                idle.append((last, t))
            down_since = t
        elif not d:
            down_since, last = None, t
    out, t_last = [], 0
    while t_last + DUMP_EVERY_S * 1e6 < span_us:
        lo, hi = t_last + 5e6, t_last + DUMP_EVERY_S * 1e6
        cand = [(b - a, a, b) for a, b in idle if a < hi and b > lo]
        if cand:
            _, a, b = max(cand)
            t = max(a, lo) + 200_000
        else:
            t = hi              # no idle gap: dump anyway (it lands in a gesture, the ring would lose frames)
        out.append(int(t))
        t_last = t
    return out


KLOG_HZ = 19.2e6            # klog [s] = mach absolute / 19.2 MHz (the replay's T0 is mach absolute)
LAUNCH_TOL_S = 1.5


def fidelity(h, klog):
    """('ok' | 'diverged', cut s from T0 or None, launches seen): each launch of the session matched in order within
    LAUNCH_TOL_S of its time; the first one missing (or an app of the session launched when none was due) makes the
    run diverge from the start of the segment before it: the earlier phases still count, the rest is 'diverged'"""
    m = re.search(r'SWEET REPLAY: start \d+ samples T0 (\d+)', klog)
    if not m:
        return 'no-start', None, []
    t0 = int(m.group(1)) / KLOG_HZ
    names = {n for _, n in h.get('launches', [])} | {x for x in h.get('warm', '-').split() if x != '-'}
    got = [(float(mm.group(1)) - t0, mm.group(2)) for mm in
           re.finditer(r'^\[\s*([\d.]+)\]\s*exec (\S+)\s*$', klog, re.M) if mm.group(2) in names]
    got = [g for g in got if g[0] > -1]
    exp = sorted(h.get('launches', []))
    used, fail = set(), None
    for t, n in exp:
        i = next((i for i, (gt, gn) in enumerate(got) if i not in used and gn == n and abs(gt - t) <= LAUNCH_TOL_S),
                 None)
        if i is None:
            fail = t
            break
        used.add(i)
    extra = [gt for i, (gt, gn) in enumerate(got) if i not in used and (fail is None or gt < fail)]
    if extra:
        fail = min(extra + ([fail] if fail is not None else []))
    seen = [f'{gn}@{gt:.1f}' for gt, gn in got]
    if fail is None:
        return 'ok', None, seen
    prev = max([t for t, n in exp if t < fail - 0.001], default=0.0)
    return 'diverged', max(0.0, prev - 0.5), seen, t0


def klog_cut(kl_path, pos0, run):
    with open(kl_path, 'rb') as f:
        f.seek(pos0)
        txt = f.read().replace(b'\0', b'').decode(errors='replace')
    return txt


def run_once(a, label):
    run = f'{label}-{time.strftime("%H%M%S")}'
    rdir = os.path.join(P, 'logs', 'replay-bench', run)
    os.makedirs(rdir, exist_ok=True)
    h, rows = tr.load(a.replay)
    span_us = rows[-1][0]
    # 1. temperature
    t0w, tm = time.time(), temp_max()
    while tm is not None and tm > a.temp_max and time.time() - t0w < 180:
        log(f'temp {tm:.1f} C > {a.temp_max}: waiting')
        time.sleep(10)
        tm = temp_max()
    log(f'{run}: temp {tm} C (waited {time.time() - t0w:.0f} s)')
    # 2. reset
    if not a.no_reset:
        ok, what = reset(h)
        if not ok:
            log(f'reset failed: {what}: run skipped')
            return None
        log(f'reset: {what}')
    kl = tr.Klog()
    pos0 = kl.pos
    # 3. upload first (takes ~1 s), then markers + ring, then go
    tr.upload(a.replay, kl)
    pace0 = (sh('/var/local/bin/sctl kern.sweet_pace_trace').split() or ['0'])[-1]
    sh('/var/local/bin/sctl kern.sweet_pace_dump 1')
    sh('/var/local/bin/sctl kern.sweet_pace_trace 13')
    tr.send(f'fpsbench-start {run}')
    trace_out = None
    if a.trace:
        trace_out = f'/var/tmp/rb-{run}.swtr'
        secs = int(span_us / 1e6) + 8
        sh(f'/var/local/bin/sweettrace -t {secs} -d 1 -n -c 0x21/0xa6,0x31 -m 8388608 -o {trace_out} '
           f'> /var/tmp/rb-{run}.out 2>&1 &')
        time.sleep(2)
    marks = phases(h, rows)
    dumps = dump_times(rows, span_us)
    sched = sorted([(t, 'mark', n) for t, n in marks] + [(t, 'dump', '') for t in dumps])
    tr.send('replay go 1500')
    host_t0 = time.time() + 1.5
    ln, m = kl.wait(r'SWEET REPLAY: start (\d+) samples', 15)
    if ln is None:
        log('replay did not start (old kernel?)')
        return None
    log(f'replay started: {len(rows)} samples, {span_us / 1e6:.0f} s, {len(marks)} phases, {len(dumps)} ring dumps')

    spans, events, stop = down_spans(rows), [], threading.Event()
    prompt_t = [p['t'] for p in h.get('prompts', [])]

    def worker():
        for t, kind, n in sched:
            wait = host_t0 + t / 1e6 - time.time()
            if wait > 0:
                time.sleep(wait)
            if kind == 'mark':
                tr.send(f'p phase {n}')
                # an app phase: a stray alert 2 s in (not near a prompt of the session: prompt_watch has those)
                if n != 'homescreen' and not any(abs(t / 1e6 + 2 - pt) < 25 for pt in prompt_t):
                    threading.Timer(2.0, stray_alert, (spans, host_t0, events, n)).start()
            else:
                sh('/var/local/bin/sctl kern.sweet_pace_dump 1')
    th = threading.Thread(target=worker, daemon=True)
    th.start()
    pw = threading.Thread(target=prompt_watch, args=(h, spans, host_t0, stop, events), daemon=True)
    pw.start()
    done, _ = kl.wait(r'SWEET REPLAY: (done|stopped)', span_us / 1e6 + 40)
    stop.set()
    th.join(timeout=5)
    pw.join(timeout=5)
    for e in events:
        log(e)
    open(os.path.join(rdir, 'popups.txt'), 'w').write(''.join(e + '\n' for e in events) or 'none\n')
    time.sleep(1.8)             # the last animation (WIN 1.6 s after the last lift)
    sh('/var/local/bin/sctl kern.sweet_pace_dump 1')
    time.sleep(1)
    sh(f'/var/local/bin/sctl kern.sweet_pace_trace {pace0}')
    tr.send(f'fpsbench-end {run}')
    kl.wait(rf'fpsbench-end {re.escape(run)}', 20)
    time.sleep(1.5)             # the dump lines behind it
    klog = klog_cut(kl.path, pos0, run)
    kpath = os.path.join(rdir, 'klog.txt')
    open(kpath, 'w').write(klog)
    # 5. fidelity: up to where the run did what the session did; the rest becomes phase 'diverged'
    fr = fidelity(h, klog)
    fid, cut, got = fr[0], fr[1], fr[2]
    late = re.search(r'late p50/p99/max (\d+)/(\d+)/(\d+) us', done or '')
    log(f'replay: {(done or "no done line").strip()}')
    if cut is not None:
        fid = f'diverged@{cut:.1f}s'
        with open(kpath, 'a') as f:      # bench-pace: the last mark at or before a frame names its phase
            f.write(f'\n[{fr[3] + cut:12.3f}] SWEET PHASE: diverged\n')
    want = [f'{n}@{t:.1f}' for t, n in sorted(h.get('launches', []))]
    log(f'launches: {fid} (want {want}, got {got})')
    # 4. pacing
    out = subprocess.run([sys.executable, '-I', os.path.join(HERE, 'bench-pace.py'), kpath, run, '--tsv',
                          os.path.join(P, 'logs', 'replay-pace.tsv'), '--hz', str(a.hz)],
                         capture_output=True, text=True)
    print(out.stdout + out.stderr, flush=True)
    open(os.path.join(rdir, 'pace.txt'), 'w').write(out.stdout + out.stderr)
    tsv = os.path.join(P, 'logs', 'replay-bench.tsv')
    new = not os.path.exists(tsv)
    with open(tsv, 'a') as f:
        if new:
            f.write('run\tlabel\treplay\ttemp0\tfidelity\tlaunches\tlate_p50_us\tlate_p99_us\tlate_max_us\tdone\n')
        f.write('\t'.join(str(x) for x in (run, label, os.path.basename(a.replay), tm, fid, ','.join(got),
                                          *(late.groups() if late else ('-', '-', '-')),
                                          (done or '-').strip().split('SWEET REPLAY: ')[-1])) + '\n')
    if trace_out:
        time.sleep(8)
        pull = pa('get', trace_out, os.path.join(rdir, 'trace.swtr'), timeout=900)
        log(f'trace: {pull.splitlines()[-1] if pull else "?"}')
        sh(f'/var/local/bin/toybox rm -f {trace_out}')
        subprocess.run([sys.executable, '-I', os.path.join(HERE, 'session-analyse.py'), rdir, '--klog', kpath,
                        '--out', os.path.join(rdir, 'session')])
        subprocess.run([sys.executable, '-I', os.path.join(HERE, 'frame-causes.py'), rdir])
    return run, fid


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('label')
    ap.add_argument('--replay', required=True)
    ap.add_argument('--runs', type=int, default=1)
    ap.add_argument('--trace', action='store_true')
    ap.add_argument('--temp-max', type=float, default=45.0)
    ap.add_argument('--no-reset', action='store_true')
    ap.add_argument('--hz', type=float, default=90.0)
    a = ap.parse_args()
    if not re.match(r'^[A-Za-z0-9._]+$', a.label):
        sys.exit('LABEL: letters, digits, . and _ (the run name adds -HHMMSS)')
    res = []
    for i in range(a.runs):
        log(f'run {i + 1}/{a.runs}')
        r = run_once(a, a.label)
        if r:
            res.append(r)
    ok = [r for r, f in res if f == 'ok']
    log(f'{len(res)} run(s), {len(ok)} whole: {", ".join(f"{r} {f}" for r, f in res)} (a diverged run counts up to '
        f'its cut; phase "diverged" is the rest)')
    if res:
        out = subprocess.run([sys.executable, '-I', os.path.join(HERE, 'bench-pace.py'), '--summary',
                              os.path.join(P, 'logs', 'replay-pace.tsv'), a.label], capture_output=True, text=True)
        print(out.stdout + out.stderr)


if __name__ == '__main__':
    main()
