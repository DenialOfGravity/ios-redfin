#!/usr/bin/env python3
"""netlog-rx.py [--port 6666] [--dir LOGDIR]: receive the kernel's NETLOG (xnu 1313 stall-det: every klog line as
UDP 192.168.7.2 -> 192.168.7.1:6666, sent by the kernel itself over ue0) and write
LOGDIR/netlog-<date>-<time>.txt, each line prefixed with the host's wall clock ("2026-11-25 21:03:04.123 ").
A new file starts when the kernel's uptime stamp ("[ sss.mmm]") goes backwards by more than 30 s (a new boot).
Datagrams are concatenated; a line is stamped when its newline arrives. Partial lines buffered at crash/reset
are flushed after 0.5 s of silence (or immediately on SIGUSR1) so the final bytes are never lost.
Lines carrying "SWEET STALL" are also appended to LOGDIR/netlog-stall.txt.
State is tracked in LOGDIR/.netlog-state.json for pa crashdump.
"""
import argparse, datetime, json, os, re, signal, socket, sys, time

ap = argparse.ArgumentParser()
ap.add_argument('--port', type=int, default=6666)
import os as _os, sys as _sys; _sys.path.insert(0, _os.path.dirname(_os.path.realpath(__file__)))
from pf_env import get_pf as _get_pf
ap.add_argument('--dir', default=os.path.join(_get_pf(), 'logs'))
a = ap.parse_args()

os.makedirs(a.dir, exist_ok=True)
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
s.bind(('0.0.0.0', a.port))
s.settimeout(0.5)

TS = re.compile(rb'^\[ *(\d+)\.(\d+)\]')
f = None
cur_path = None
last_up = None
last_rx = 0.0
last_state_save = 0.0
line_count = 0
part = b''
flush_req = False
stall = open(os.path.join(a.dir, 'netlog-stall.txt'), 'ab', buffering=0)
state_path = os.path.join(a.dir, '.netlog-state.json')


def save_state(force=False):
    global last_state_save
    now_t = time.time()
    if not force and (now_t - last_state_save) < 1.0:
        return
    last_state_save = now_t
    tmp = state_path + '.tmp'
    try:
        with open(tmp, 'w') as sf:
            json.dump({
                'pid': os.getpid(),
                'port': a.port,
                'file': cur_path,
                'last_up': last_up,
                'last_rx': last_rx,
                'lines': line_count,
            }, sf)
        os.replace(tmp, state_path)
    except OSError:
        pass


def flush_part(reason='silence'):
    global part, line_count
    if not part or f is None:
        return
    now = datetime.datetime.now().isoformat(' ', 'milliseconds').encode()
    rec = now + b' ' + part + b' [partial:' + reason.encode() + b']\n'
    f.write(rec)
    line_count += 1
    if b'SWEET STALL' in part:
        stall.write(rec)
    part = b''
    save_state(force=True)


def on_usr1(_signum, _frame):
    global flush_req
    flush_req = True


signal.signal(signal.SIGUSR1, on_usr1)


def newfile(why):
    global f, cur_path, line_count
    flush_part('rotate')
    if f:
        f.close()
    cur_path = os.path.join(a.dir, 'netlog-%s.txt' % datetime.datetime.now().strftime('%Y%m%d-%H%M%S'))
    f = open(cur_path, 'ab', buffering=0)
    line_count = 0
    print('%s netlog-rx: -> %s (%s)' % (datetime.datetime.now().isoformat(' ', 'milliseconds'), cur_path, why), flush=True)
    save_state(force=True)


newfile('start, port %d' % a.port)
while True:
    if flush_req:
        flush_req = False
        flush_part('sigusr1')
    try:
        d, src = s.recvfrom(65536)
    except socket.timeout:
        if part and (time.time() - last_rx) >= 0.5:
            flush_part('silence')
        continue
    except InterruptedError:
        continue

    last_rx = time.time()
    now = datetime.datetime.now().isoformat(' ', 'milliseconds').encode()
    part += d
    *lines, part = part.split(b'\n')
    out = []
    for l in lines:
        m = TS.match(l)
        if m:
            up = int(m.group(1)) + int(m.group(2)) / 1000.0
            if last_up is not None and up + 30 < last_up:
                if out:
                    f.write(b''.join(out))
                    line_count += len(out)
                    out = []
                newfile('uptime %.3f -> %.3f: new boot' % (last_up, up))
            last_up = up
        rec = now + b' ' + l + b'\n'
        out.append(rec)
        if b'SWEET STALL' in l:
            stall.write(rec)
    if out:
        f.write(b''.join(out))
        line_count += len(out)
        save_state(force=False)
