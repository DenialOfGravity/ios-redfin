#!/usr/bin/env python3
"""netlog-rx.py [--port 6666] [--dir LOGDIR]: receive the kernel's NETLOG (xnu 1313 stall-det: every klog line as
UDP 192.168.7.2 -> 192.168.7.1:6666, sent by the kernel itself over ue0) and write
LOGDIR/netlog-<date>-<time>.txt, each line prefixed with the host's wall clock ("2026-11-25 21:03:04.123 ").
A new file starts when the kernel's uptime stamp ("[ sss.mmm]") goes backwards by more than 30 s (a new boot).
Datagrams are concatenated; a line is stamped when its newline arrives. Lines carrying "SWEET STALL" are also
appended to LOGDIR/netlog-stall.txt. Run in the background:
  nohup python3 -u tools-claude/netlog-rx.py >> logs/netlog-rx.out 2>&1 &
"""
import argparse, datetime, os, re, socket, sys

ap = argparse.ArgumentParser()
ap.add_argument('--port', type=int, default=6666)
ap.add_argument('--dir', default='/mnt/d/ClaudeProjects/iOS_Pixel5/logs')
a = ap.parse_args()

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
s.bind(('0.0.0.0', a.port))
TS = re.compile(rb'^\[ *(\d+)\.(\d+)\]')
f = None
last_up = None
part = b''
stall = open(os.path.join(a.dir, 'netlog-stall.txt'), 'ab', buffering=0)


def newfile(why):
    global f
    if f:
        f.close()
    name = os.path.join(a.dir, 'netlog-%s.txt' % datetime.datetime.now().strftime('%Y%m%d-%H%M%S'))
    f = open(name, 'ab', buffering=0)
    print('%s netlog-rx: -> %s (%s)' % (datetime.datetime.now().isoformat(' ', 'milliseconds'), name, why), flush=True)


newfile('start, port %d' % a.port)
while True:
    d, src = s.recvfrom(65536)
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
                    out = []
                newfile('uptime %.3f -> %.3f: new boot' % (last_up, up))
            last_up = up
        rec = now + b' ' + l + b'\n'
        out.append(rec)
        if b'SWEET STALL' in l:
            stall.write(rec)
    if out:
        f.write(b''.join(out))
