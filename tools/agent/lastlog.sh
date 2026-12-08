#!/bin/bash
# lastlog.sh [--current] [--lines N]: the previous boot's klog from the reset-surviving copy in the alt_ramoops
# carve-out (xnu 1311 stall-det, LASTLOG: 0xb8241000, two 2 MB slots, bsd/dev/sweet_ufs.c).
# The running kernel names the previous slot in kern.sweet_lastlog; this reads its header and ring through the
# file server's /dev/pmem (tools/flame-files.py read, as klog.py), unwraps it and writes
# logs/lastlog-<date>.txt, then prints the last N (60) lines and every "SWEET STALL" line.
# --current: this boot's slot instead (checks that lines land in the copy).
# Read only. Needs the phone up in iOS (pa sh) and a 1311+ kernel.
set -uo pipefail
. "$(dirname "$(readlink -f "$0")")/pf-env.sh"
REPO=${REPO:-$HOME/ios-redfin}
which=prev lines=60
while [ $# -gt 0 ]; do
	case $1 in
	--current) which=cur;;
	--lines) lines=$2; shift;;
	*) echo "usage: lastlog.sh [--current] [--lines N]"; exit 2;;
	esac
	shift
done
desc=$(pa sh '/var/local/bin/sctl kern.sweet_lastlog' 2>/dev/null | tr -d '\r')
[ -n "$desc" ] || { echo "lastlog: no kern.sweet_lastlog (phone down or kernel before 1311)"; exit 1; }
echo "$desc"
out=$P/logs/lastlog-$(date +%Y%m%d-%H%M%S)$([ $which = cur ] && echo -current).txt
if [ "$which" = prev ] && printf '%s' "$desc" | grep -q 'ufs crash #'; then
	pa sh '/var/local/bin/sctl kern.sweet_lastlog_text' 2>/dev/null | sed '1s/^kern\.sweet_lastlog_text: //' > "$out"
	python3 - "$out" "$lines" <<'PY'
import sys
out, nlines = sys.argv[1], int(sys.argv[2])
text = open(out, errors='replace').read()
L = text.splitlines()
print('-> %s (%d bytes, %d lines)' % (out, len(text), len(L)))
print('---- last %d lines' % nlines)
print('\n'.join(L[-nlines:]))
st = [l for l in L if 'SWEET STALL' in l or 'panic(cpu' in l]
print('---- %d SWEET STALL / panic lines' % len(st))
print('\n'.join(st))
PY
	exit 0
fi
cd "$REPO" && python3 -I - "$which" "$desc" "$out" "$lines" <<'PY'
import re, struct, subprocess, sys, time
which, desc, out, nlines = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
BASE, SLOT, HDR = 0xb8241000, 2 << 20, 0x1000
if which == 'prev':
    m = re.search(r'slot (\d) pa 0x([0-9a-f]+)', desc)
    if not m:
        sys.exit('lastlog: the kernel saw no previous boot in the region')
    slot = int(m.group(1))
else:
    slot = None         # this boot: the valid slot with the highest boot counter (read below)
TMP = '/tmp/lastlog.bin'

def rd(pa, n):
    n4 = (n + 3) & ~3
    for k in range(3):
        try:
            subprocess.run(['python3', '-I', 'tools/flame-files.py', 'read', '/dev/pmem', hex(pa), str(n4), TMP],
                           check=True, timeout=30 + n4 // 50000, stdout=subprocess.DEVNULL)
            d = open(TMP, 'rb').read()
            if len(d) == n4:
                return d[:n]
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as e:
            print('lastlog: read 0x%x+%d failed (%s), try %d' % (pa, n4, type(e).__name__, k + 1), file=sys.stderr)
        time.sleep(1 + k)
    sys.exit('lastlog: /dev/pmem read 0x%x+%d failed 3 times' % (pa, n4))

if slot is None:
    best = None
    for k in (0, 1):
        hh = rd(BASE + k * SLOT, 88)
        if hh[:8] == b'SWEETLL1' and struct.unpack_from('<I', hh, 12)[0] == k:
            bt = struct.unpack_from('<Q', hh, 16)[0]
            if best is None or bt > best[1]:
                best = (k, bt)
    if best is None:
        sys.exit('lastlog: no valid slot')
    slot = best[0]
hpa = BASE + slot * SLOT
h = rd(hpa, 88)
magic, ver, hslot, boot = struct.unpack_from('<8sIIQ', h, 0)
uuid = h[24:64].split(b'\0')[0].decode('latin1')
wpos, last_abs, size = struct.unpack_from('<QQI', h, 64)
if magic != b'SWEETLL1' or ver != 1 or hslot != slot:
    sys.exit('lastlog: slot %d at 0x%x has no valid header (%r)' % (slot, hpa, magic))
ms = last_abs // 19200
print('slot %d boot %d uuid %s: %d bytes written%s, last write at uptime %d.%03d s' %
      (slot, boot, uuid, wpos, ' (wrapped)' if wpos > size else '', ms // 1000, ms % 1000))
data = b''
n, off = min(wpos, size), 0
while off < n:
    m = min(n - off, 1 << 20)
    data += rd(hpa + HDR + off, m)
    off += m
if wpos > size:
    s = wpos % size
    data = data[s:] + data[:s]
text = data.replace(b'\0', b'').decode('latin1')
open(out, 'w').write(text)
L = text.split('\n')
print('-> %s (%d lines)' % (out, len(L)))
print('---- last %d lines' % nlines)
print('\n'.join(L[-nlines:]))
st = [l for l in L if 'SWEET STALL' in l]
print('---- %d SWEET STALL lines' % len(st))
print('\n'.join(st))
PY
