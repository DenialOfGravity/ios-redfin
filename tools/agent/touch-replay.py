#!/usr/bin/env python3
"""touch-replay.py: replay a recorded touch stream on the phone, sample for sample, with its own timing (GPU-28).

  touch-replay.py extract SESSION_DIR OUT.tsv [--from S] [--to S]   a pa session -> a replay file
  touch-replay.py info FILE                                         what a replay file holds
  touch-replay.py upload FILE                                       put it in the kernel (replay begin/add)
  touch-replay.py play FILE [--delay MS] [--no-wait]                upload, then play it and wait for the end
  touch-replay.py stop | status

The kernel command server (bsd/dev/sweet_usb.c, "replay ...", GPU-28) holds the samples and plays them from a
priority-92 kernel thread at each sample's absolute deadline, through sweet_hid_touch, the path a real finger takes:
neither UDP nor this PC's timing reaches the replay. Replayed touches are TOUCH events in a sweettrace like real ones,
so session-analyse.py / bench-pace.py read a replayed run as they read the original.

extract: the TOUCH samples of every chunk (finger, down, x, y in panel pixels, ~180 Hz). Gestures the trace lost
(pa session's chunk loop has 0.35-0.47 s gaps between chunk files) are rebuilt from the klog's "SWEET HID: touch N
down/up at X,Y" lines as straight lines at 180 Hz (src 'klog' in the file; 'info' counts them). The header keeps what a
benchmark needs: each gesture (time, kind, app, from session.json), the apps the session cold-launched in order
(klog "exec NAME"), the apps it used warm (no exec), so a run can reset the phone to the same start.

Orientation: a row with finger 10 sets the phone's orientation (down = UIDeviceOrientation 1-4): the kernel fakes the
accelerometer to it and drops the live sensor until the replay ends, so the UI turns as it did in the session and not
with how the phone lies on the desk. The first row is the session's orientation at its first touch. Sources, best
first: the trace's MOTION events (kernels with GPU-28), else the klog's sparse accel lines (one sample in 1000).

File: '#' header lines (key value), then rows "t_us finger down x y src" (t_us from the first sample).
Upload: "replay add IDX ..." packets of <= 1300 bytes to udp 192.168.7.2:5141; the replies come back through the
kernel log, read from sweetmon's klog file (logs/mon/now.json klog.file; the live-log port 5140 is sweetmon's);
a missing packet is simply sent again (the kernel overwrites by index).
"""
import argparse, bisect, importlib.util, json, os, re, socket, struct, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
PHONE = ('192.168.7.2', 5141)
ORIENT_F = 10                   # 'finger' 10 in a replay: an orientation entry (down = UIDeviceOrientation)
RATE_US = 1e6 / 180.0           # the digitizer's sample interval (dt p50 5.56 ms in gpu28-manual)
HID = re.compile(r'^\[\s*([\d.]+)\]\s*SWEET HID: touch (\d+) (down|up) at (\d+),(\d+)')
EXEC = re.compile(r'^\[\s*([\d.]+)\]\s*exec (\S+)\s*$')
NOT_APPS = {'SpringBoard', 'Spotlight', 'SpringBoardHome', 'PosterBoard'}
BUNDLE = {'AppStore': 'com.apple.AppStore', 'MobileSafari': 'com.apple.mobilesafari', 'Preferences':
          'com.apple.Preferences', 'MobileNotes': 'com.apple.mobilenotes', 'MobilePhone': 'com.apple.mobilephone',
          'MobileTimer': 'com.apple.mobiletimer', 'Weather': 'com.apple.weather', 'MobileSlideShow':
          'com.apple.mobileslideshow', 'MobileMail': 'com.apple.mobilemail', 'Music': 'com.apple.Music',
          'Maps': 'com.apple.Maps', 'Camera': 'com.apple.camera', 'MobileCal': 'com.apple.mobilecal'}


def P():
    p = os.environ.get('P')
    if p:
        return p
    sys.exit('touch-replay: $P not set (source tools/agent/pf-env.sh)')


# ---------------------------------------------------------------- extract
def extract(a):
    spec = importlib.util.spec_from_file_location('sa', os.path.join(HERE, 'session-analyse.py'))
    sa = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(sa)
    d = a.session
    m = json.load(open(os.path.join(d, 'manifest.json')))
    g = sa.G()
    carry = None
    for c in m['chunks']:
        carry = sa.scan_chunk(os.path.join(d, c['file']), g, lambda s: None, carry)
    if carry is not None:
        sa.flush_carry(carry, g)
    ch = sorted(g.chunks)
    t0 = ch[0][0]
    lo = t0 + (a.t_from or 0)
    hi = t0 + a.t_to if a.t_to is not None else ch[-1][1] + 1
    gaps = [(x[1], y[0]) for x, y in zip(ch, ch[1:])]
    # (t, finger, down, x, y, src)
    S = [(e[0], int(e[3]), int(e[4]), int(e[5]), int(e[6]), 'trace') for e in g.sw['TOUCH'] if lo <= e[0] <= hi]
    S.sort()
    st = [s[0] for s in S]
    # klog lines: rebuild what the trace did not see
    kl = []
    kpath = os.path.join(d, 'klog.txt')
    execs = []
    if os.path.exists(kpath):
        for ln in open(kpath, errors='replace'):
            mm = HID.match(ln)
            if mm:
                kl.append((float(mm.group(1)), int(mm.group(2)), mm.group(3) == 'down', int(mm.group(4)),
                           int(mm.group(5))))
                continue
            mm = EXEC.match(ln)
            if mm and lo <= float(mm.group(1)) <= hi:
                execs.append((float(mm.group(1)), mm.group(2)))

    def covered(t, f, down):
        i = bisect.bisect_left(st, t - 0.015)
        while i < len(S) and S[i][0] <= t + 0.015:
            if S[i][1] == f and S[i][2] == (1 if down else 0):
                return True
            i += 1
        return False

    def in_gap(t):
        return any(x - 0.02 <= t <= y + 0.02 for x, y in gaps)
    rebuilt, extra = [], []
    kl = [k for k in kl if lo <= k[0] <= hi]
    for i, (t, f, down, x, y) in enumerate(kl):
        if not down or covered(t, f, True) or not in_gap(t):
            continue
        # the gesture's end: its up line (also lost: a straight line to it) or the first trace sample after the gap
        up = next((k for k in kl[i + 1:] if k[1] == f and not k[2]), None)
        nxt = next((s for s in S if s[0] > t and s[1] == f), None)
        if up is not None and not covered(up[0], f, False):
            end, lift = (up[0], up[3], up[4]), True
        elif nxt is not None:
            end, lift = (nxt[0], nxt[3], nxt[4]), False
        else:
            continue
        n = max(1, int((end[0] - t) * 1e6 / RATE_US))
        for k in range(n):
            u = k / n
            extra.append((t + (end[0] - t) * u, f, 1, round(x + (end[1] - x) * u), round(y + (end[2] - y) * u), 'klog'))
        if lift:
            extra.append((end[0], f, 0, end[1], end[2], 'klog'))
        rebuilt.append((t, f, x, y, end[0], end[1], end[2], lift))
    S = sorted(S + extra)
    if not S:
        sys.exit('no touch samples in the window')
    org = S[0][0]
    # orientation: the UI turns with the phone, and a tap lands on another layout when it has turned
    orients, osrc = orientations(g, kpath, lo, hi)
    first = next((n for t, n in reversed(orients) if t <= org), orients[0][1] if orients else 1)
    O = [(org, ORIENT_F, first, 0, 0, osrc)] + [(t, ORIENT_F, n, 0, 0, osrc) for t, n in orients if t > org]
    O = [o for i, o in enumerate(O) if i == 0 or o[2] != O[i - 1][2]]
    S = sorted(S + O, key=lambda s: (s[0], s[1] != ORIENT_F))
    sess = json.load(open(os.path.join(d, 'session.json'))) if os.path.exists(os.path.join(d, 'session.json')) else {}
    # prompts: a tap the session delivered to SpringBoard in the middle of an app's gestures answered a system alert
    # over that app (gpu28-manual: Spotify's notification request, "Allow"). Such an alert comes up after the app's own
    # (network) start-up, so not at the same moment in every run: the tap leaves the stream and replay-bench.py taps
    # the alert's button under the session's tap point whenever the alert shows (or nothing, if it never does)
    prompts = []
    G = [x for x in sess.get('gestures', []) if lo <= t0 + x['t'] <= hi]
    for i in range(1, len(G) - 1):
        x, pv, nx = G[i], G[i - 1], G[i + 1]
        if x['kind'] == 'tap' and x['app'] in NOT_APPS and pv['app'] == nx['app'] and pv['app'] not in NOT_APPS:
            ta, tb = t0 + x['t'] - 0.02, t0 + x['t'] + x['dur_ms'] / 1000 + 0.03
            pos = [int(v) for v in x['pos'].split(',')[:2]]
            S = [s for s in S if not (s[1] == 0 and ta <= s[0] <= tb)]
            prompts.append((t0 + x['t'], pos[0], pos[1], pv['app'], x['n']))
    apps = set()
    out = open(a.out, 'w')
    w = out.write
    w(f'# touch-replay 1\n# source {os.path.abspath(d)}\n# window_s {lo - t0:.3f} {hi - t0:.3f}\n')
    w(f'# origin_session_s {org - t0:.6f}\n# samples {len(S)}\n# span_us {round((S[-1][0] - org) * 1e6)}\n')
    w(f'# rebuilt_gestures {len(rebuilt)}\n# orientation_source {osrc}\n')
    w(f'# orientations {" ".join(f"{round((o[0] - org) * 1e6)}:{o[2]}" for o in O)}\n')
    for r in rebuilt:
        w(f'# rebuilt {round((r[0] - org) * 1e6)} f{r[1]} {r[2]},{r[3]} -> {r[5]},{r[6]} {"lift" if r[7] else "joins trace"}'
          f' {round((r[4] - r[0]) * 1000)} ms\n')
    for t, x, y, app, n in prompts:
        w(f'# prompt {round((t - org) * 1e6)} {x} {y} {app} g{n}\n')
    for gg in sess.get('gestures', []):
        ts = t0 + gg['t']
        if not lo <= ts <= hi:
            continue
        apps.add(gg['app'])
        w(f'# g {gg["n"]} {round((ts - org) * 1e6)} {gg["dur_ms"]} {gg["app"]} {gg["kind"].replace(" ", "_")}\n')
    for s in sess.get('slow', []):
        if s.get('app') and lo <= t0 + s['t'] <= hi:
            apps.add(s['app'])
    apps -= NOT_APPS
    cold = [n for t, n in execs if n in apps]
    warm = sorted(apps - set(cold))
    w(f'# launch_order {" ".join(cold) or "-"}\n# kill {" ".join(sorted(set(cold))) or "-"}\n')
    for t, n in execs:
        if n in apps:
            w(f'# launch {round((t - org) * 1e6)} {n}\n')
    w(f'# warm {" ".join(warm) or "-"}\n')
    for x in warm:
        if x not in BUNDLE:
            print(f'warning: no bundle id known for warm app {x}: a run cannot pre-launch it', file=sys.stderr)
    w('# columns t_us finger down x y src\n')
    for s in S:
        w(f'{round((s[0] - org) * 1e6)}\t{s[1]}\t{s[2]}\t{s[3]}\t{s[4]}\t{s[5]}\n')
    out.close()
    print(f'{a.out}: {len(S)} samples over {(S[-1][0] - org):.1f} s ({len(extra)} rebuilt from klog in {len(rebuilt)}'
          f' gestures); orientation {[o[2] for o in O]} ({osrc}); launch order {cold}; warm {warm}')


def accel_orient(x, y, android=True):
    """UIDeviceOrientation 1-4 from gravity in g (Android frame: the axis pointing up reads +1 g, as `m rot`'s table;
    iOS frame, the klog's SWEET MOTION lines: -1 g); None when the phone lies flat (iOS keeps the UI as it is)"""
    if not android:
        x, y = -x, -y
    if max(abs(x), abs(y)) < 0.55:
        return None
    if abs(y) >= abs(x):
        return 1 if y > 0 else 2
    return 3 if x > 0 else 4


def orientations(g, kpath, lo, hi):
    """[(mach s, N)] orientation changes and where they came from: the trace's MOTION events (kernels with GPU-28:
    sensd's orientation samples, else accel held 0.35 s), else the klog's sparse accel lines (every 1000th sample)"""
    mo = sorted(e for e in g.sw.get('MOTION', []) if lo <= e[0] <= hi)
    out = []
    if mo:
        f32 = lambda v: struct.unpack('<f', struct.pack('<I', v & 0xffffffff))[0]
        ori = [(e[0], int(round(f32(e[4])))) for e in mo if e[3] == 10]
        if ori:
            for t, n in ori:
                if 1 <= n <= 4 and (not out or out[-1][1] != n):
                    out.append((t, n))
            return out, 'trace-orientation'
        cand, since = None, None
        for e in mo:
            if e[3] != 13:
                continue
            o = accel_orient(f32(e[4]) / 9.807, f32(e[5]) / 9.807)
            if o is None or (out and out[-1][1] == o):
                cand = None
                continue
            if o != cand:
                cand, since = o, e[0]
            elif e[0] - since >= 0.35:
                out.append((since, o))
                cand = None
        return out, 'trace-accel'
    if kpath and os.path.exists(kpath):
        rx = re.compile(r'^\[\s*([\d.]+)\]\s*SWEET MOTION: accel #\d+: x (-?\d+) y (-?\d+) z (-?\d+) mg')
        for ln in open(kpath, errors='replace'):
            m = rx.match(ln)
            if m and float(m.group(1)) <= hi:
                o = accel_orient(int(m.group(2)) / 1000, int(m.group(3)) / 1000, android=False)
                if o is not None and (not out or out[-1][1] != o):
                    out.append((float(m.group(1)), o))
        if out:
            return out, 'klog-sparse (one accel sample in 1000: rotations between them are not seen)'
    return [], 'none (portrait assumed)'


# ---------------------------------------------------------------- file
def load(path):
    hdr, rows, gest = {}, [], []
    for ln in open(path):
        if ln.startswith('#'):
            k, _, v = ln[1:].strip().partition(' ')
            if k == 'g':
                n, t, dur, app, kind = v.split(' ', 4)
                gest.append(dict(n=int(n), t_us=int(t), dur_ms=int(dur), app=app, kind=kind))
            elif k == 'rebuilt':
                hdr.setdefault('rebuilt', []).append(v)
            elif k == 'launch':
                t, n = v.split()
                hdr.setdefault('launches', []).append((int(t) / 1e6, n))
            elif k == 'prompt':
                t, x, y, app, n = v.split()
                hdr.setdefault('prompts', []).append(dict(t=int(t) / 1e6, x=int(x), y=int(y), app=app, g=n))
            else:
                hdr[k] = v
            continue
        p = ln.split()
        if len(p) >= 5:
            rows.append((int(p[0]), int(p[1]), int(p[2]), int(p[3]), int(p[4])))
    hdr['gestures'] = gest
    return hdr, rows


def info(a):
    h, rows = load(a.file)
    print(f'{a.file}: {len(rows)} samples, {int(h.get("span_us", 0)) / 1e6:.1f} s, {len(h["gestures"])} gestures, '
          f'{h.get("rebuilt_gestures", 0)} rebuilt from the klog')
    for k in ('source', 'launch_order', 'kill', 'warm'):
        print(f'  {k}: {h.get(k, "-")}')


# ---------------------------------------------------------------- phone
class Klog:
    """new kernel log lines, from sweetmon's klog file (the live-log port belongs to sweetmon)"""

    def __init__(self):
        now = json.load(open(os.path.join(P(), 'logs', 'mon', 'now.json')))
        f = now['klog']['file']
        self.path = f if os.path.isabs(f) else os.path.join(P(), f)
        self.pos = os.path.getsize(self.path)
        self.buf = ''

    def lines(self):
        sz = os.path.getsize(self.path)
        if sz > self.pos:
            with open(self.path, 'rb') as f:
                f.seek(self.pos)
                self.buf += f.read(sz - self.pos).replace(b'\0', b'').decode(errors='replace')
            self.pos = sz
        if '\n' not in self.buf:
            return []
        done, self.buf = self.buf.rsplit('\n', 1)
        return done.split('\n')

    def wait(self, rx, timeout):
        rx = re.compile(rx)
        end = time.time() + timeout
        while time.time() < end:
            for ln in self.lines():
                m = rx.search(ln)
                if m:
                    return ln, m
            time.sleep(0.1)
        return None, None


_tx = None


def send(text):
    global _tx
    if _tx is None:
        _tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        _tx.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    try:
        _tx.sendto(text.encode(), PHONE)
    except OSError:
        _tx.sendto(text.encode(), ('192.168.7.255', PHONE[1]))


def packets(rows, limit=1300):
    out, i = [], 0
    while i < len(rows):
        head = f'replay add {i}'
        s, j = head, i
        while j < len(rows):
            t, f, d, x, y = rows[j]
            item = f' {t} {f} {d} {x} {y}'
            if len(s) + len(item) > limit:
                break
            s += item
            j += 1
        out.append(s)
        i = j
    return out


def upload(path, kl=None, tries=5):
    h, rows = load(path)
    kl = kl or Klog()
    send(f'replay begin {len(rows)}')
    ln, _ = kl.wait(r'SWEET CMD: replay (begin \d+ ok|begin .*no memory|begin: N|busy)', 15)
    if ln is None or ' ok' not in ln:
        raise RuntimeError(f'replay begin: {ln or "no reply (old kernel without the replay command?)"}')
    pk = packets(rows)
    for attempt in range(tries):
        for p in pk:
            send(p)
            time.sleep(0.003)
        time.sleep(0.5)
        send('replay status')
        ln, m = kl.wait(r'SWEET CMD: replay status n (\d+) have (\d+)', 15)
        if m and m.group(1) == m.group(2) == str(len(rows)):
            return h, rows, len(pk)
        print(f'upload: {ln or "no status reply"}: sending again', file=sys.stderr)
    raise RuntimeError('upload incomplete after %d tries' % tries)


def play(path, delay_ms=1500, wait=True, kl=None, on_start=None):
    """upload + go; returns (header, rows, host time of T 0, start line, done line)"""
    kl = kl or Klog()
    h, rows, npk = upload(path, kl)
    send(f'replay go {delay_ms}')
    t_send = time.time()
    ln, m = kl.wait(r'SWEET REPLAY: start (\d+) samples T0 (\d+)', 15)
    if ln is None:
        raise RuntimeError('replay go: no start line')
    host_t0 = t_send + delay_ms / 1000.0
    if on_start:
        on_start(h, rows, host_t0)
    done = None
    if wait:
        span = rows[-1][0] / 1e6 if rows else 0
        done, _ = kl.wait(r'SWEET REPLAY: (done|stopped)', span + delay_ms / 1000 + 30)
    return h, rows, host_t0, ln, done


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)
    e = sp.add_parser('extract')
    e.add_argument('session')
    e.add_argument('out')
    e.add_argument('--from', dest='t_from', type=float)
    e.add_argument('--to', dest='t_to', type=float)
    sp.add_parser('info').add_argument('file')
    sp.add_parser('upload').add_argument('file')
    p = sp.add_parser('play')
    p.add_argument('file')
    p.add_argument('--delay', type=int, default=1500)
    p.add_argument('--no-wait', action='store_true')
    sp.add_parser('stop')
    sp.add_parser('status')
    a = ap.parse_args()
    if a.cmd == 'extract':
        extract(a)
    elif a.cmd == 'info':
        info(a)
    elif a.cmd == 'upload':
        h, rows, n = upload(a.file)
        print(f'uploaded {len(rows)} samples in {n} packets')
    elif a.cmd == 'play':
        h, rows, t0, start, done = play(a.file, a.delay, not a.no_wait)
        print(start.strip())
        print(done.strip() if done else ('(not waiting)' if a.no_wait else 'no done line (timeout)'))
    elif a.cmd in ('stop', 'status'):
        kl = Klog()
        send('replay ' + a.cmd)
        ln, _ = kl.wait(r'SWEET CMD: replay (status|stop)', 10)
        print(ln.strip() if ln else 'no reply')


if __name__ == '__main__':
    main()
