#!/usr/bin/env python3
"""Read the running kernel's log ring through the file server's /dev/pmem.
usage: klog.py [TOTAL_PA] [--out FILE] [--also-default] [--allow-unverified]
  (PA of _sweet_log_total; the ring pointer follows 8 bytes on)
  r9-r13 kernels: 0x101cee710   r14 (xnu 0915): 0x101d02710 (default); per build: builds/xnu/<ref>/KLOG_PA.txt
u-prof (2026-10-27): reads the 8-byte total first, then only the bytes in use (the whole ring once it wrapped)
in 1 MiB pieces, each tried 3 times with its own timeout, instead of one 4 MiB read.
HK-05 (2026-12-06): serialized under pmem-klog.lock, per-PID temp file, verified-boot check, atomic --out write."""
import argparse
import json
import os
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE)
import palock

PF = palock.pf_dir()
DEFAULT_OUT = os.path.join(PF, 'logs', 'klog.txt')
SIZE = 4 << 20
PIECE = 1 << 20


def check_boot_verified(allow_unverified: bool) -> None:
    if allow_unverified or os.environ.get('PA_KLOG_FORCE') == '1':
        return
    booted_path = os.path.join(PF, 'state', 'booted.json')
    if not os.path.exists(booted_path):
        return
    try:
        b = json.load(open(booted_path))
    except (OSError, ValueError):
        return
    st = b.get('state', '')
    if st and st not in ('verified', 'verified-rebooted'):
        raise SystemExit(
            f"klog: refusing /dev/pmem read while boot state is {st!r} (probing wrong PA can reset the phone; "
            f"run `pa snap` first or pass --allow-unverified)"
        )


def rd(pa: int, n: int, tmp_bin: str) -> bytes:
    for k in range(3):
        try:
            subprocess.run(
                ['python3', '-I', 'tools/flame-files.py', 'read', '/dev/pmem', hex(pa), str(n), tmp_bin],
                check=True,
                timeout=30 + n // 50000,
                stdout=subprocess.DEVNULL,
            )
            d = open(tmp_bin, 'rb').read()
            if len(d) == n:
                return d
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as e:
            print('klog: read 0x%x+%d failed (%s), try %d' % (pa, n, type(e).__name__, k + 1), file=sys.stderr)
        time.sleep(1 + k)
    raise SystemExit('klog: /dev/pmem read 0x%x+%d failed 3 times' % (pa, n))


def ring(total_pa: int, off: int, n: int, tmp_bin: str) -> bytes:
    out = b''
    while n > 0:
        m = min(n, PIECE)
        out += rd(total_pa + 8 + off, m, tmp_bin)
        off += m
        n -= m
    return out


def atomic_write(path: str, data: bytes) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    tmp = f'{path}.tmp.{os.getpid()}'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, path)


def main() -> None:
    ap = argparse.ArgumentParser(add_help=False)
    ap.add_argument('pa', nargs='?', default='0x101d02710')
    ap.add_argument('--out', default='')
    ap.add_argument('--also-default', action='store_true')
    ap.add_argument('--allow-unverified', action='store_true')
    a = ap.parse_args()

    total_pa = int(a.pa, 0)
    out_path = a.out or DEFAULT_OUT
    check_boot_verified(a.allow_unverified)

    tmp_bin = f'/tmp/klog-{os.getpid()}.bin'
    try:
        with palock.acquire('pmem', need_pmem=True, label=f'klog {hex(total_pa)}'):
            total = struct.unpack('<Q', rd(total_pa, 8, tmp_bin))[0]
            if total <= SIZE:
                text = ring(total_pa, 0, total, tmp_bin)
            else:
                pos = total % SIZE
                text = ring(total_pa, pos, SIZE - pos, tmp_bin) + ring(total_pa, 0, pos, tmp_bin)
    finally:
        try:
            os.unlink(tmp_bin)
        except OSError:
            pass

    atomic_write(out_path, text)
    if a.also_default and os.path.abspath(out_path) != os.path.abspath(DEFAULT_OUT):
        atomic_write(DEFAULT_OUT, text)
    print('log bytes written', total, '->', out_path)


if __name__ == '__main__':
    main()
