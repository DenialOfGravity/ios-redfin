#!/bin/bash
# wake-top.sh [--kernel BUILD_DIR] [--file SAVED] [--irq] [--reset] [--secs N]
# Symbolised kern.sweet_wake_top (xnu 1310 kernel_task wakeup profiler) from the phone.
#   kern.sweet_wake_prof must be 1 (pa state set kern.sweet_wake_prof 1 --temp); --reset clears the counts first and,
#   with --secs N, waits N s before reading (rates per second are shown from the header's "ms").
#   --file reads a saved `sctl kern.sweet_wake_top` output instead of the phone (no pa call).
#   --irq also prints kern.sweet_irq_top (INTID counts).
# Addresses: raw (slid) kernel VAs; the header's "slide" (vm_kernel_slide) is subtracted, then looked up with llvm-nm in
# BUILD_DIR/kernel.development.sweet.gz (the build folders keep the unstripped kernel; default: the last-booted image's
# kernel from agent/last-boot.txt + its README.txt, as spindump-sym.py). Events are data addresses (a driver's wait
# channel), cont/bt are code. Unresolved (kext / heap) addresses stay raw.
set -uo pipefail
. "$(dirname "$(readlink -f "$0")")/pf-env.sh"
KDIR= FILE= IRQ=0 RESET=0 SECS=0
while [ $# -gt 0 ]; do
	case $1 in
	--kernel) KDIR=$2; shift;;
	--file) FILE=$2; shift;;
	--irq) IRQ=1;;
	--reset) RESET=1;;
	--secs) SECS=$2; shift;;
	-h|--help) sed -n 2,12p "$0"; exit 0;;
	*) echo "unknown arg $1"; exit 2;;
	esac
	shift
done
if [ -z "$KDIR" ]; then
	lb=$(cat "$PF/agent/last-boot.txt" 2>/dev/null)
	KDIR=$(sed -n 's|^kernel[[:space:]]\+\(builds/xnu/[^/[:space:]]*\).*|\1|p' "$PF/$lb/README.txt" 2>/dev/null | head -1)
	[ -n "$KDIR" ] && KDIR=$PF/$KDIR
fi
[ -f "$KDIR/kernel.development.sweet.gz" ] || { echo "no kernel.development.sweet.gz in '$KDIR' (use --kernel builds/xnu/DIR)"; exit 1; }
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
if [ -n "$FILE" ]; then
	cp "$FILE" "$TMP/top.txt"
else
	if [ "$RESET" = 1 ]; then
		pa sh '/var/local/bin/sctl kern.sweet_wake_reset 1' >/dev/null
		[ "$SECS" -gt 0 ] && sleep "$SECS"
	fi
	pa sh '/var/local/bin/sctl kern.sweet_wake_top' > "$TMP/top.txt" || { echo "pa sh failed"; exit 1; }
	[ "$IRQ" = 1 ] && pa sh '/var/local/bin/sctl kern.sweet_irq_top' > "$TMP/irq.txt"
fi
# symbol table (cached beside the other symbolisers' kernels)
SYMS=$PF/work/syms/$(basename "$KDIR").nm
mkdir -p "$PF/work/syms"
if [ ! -s "$SYMS" ]; then
	gzip -dc "$KDIR/kernel.development.sweet.gz" > "$TMP/kernel"
	llvm-nm -n --defined-only "$TMP/kernel" 2>/dev/null | awk 'NF==3 && $2!~/[aA]/' > "$SYMS"
	[ -s "$SYMS" ] || { echo "llvm-nm found no symbols in $KDIR's kernel"; exit 1; }
fi
python3 - "$SYMS" "$TMP/top.txt" "$TMP/irq.txt" "$KDIR" <<'PY'
import bisect, os, re, sys
syms, top, irq, kdir = sys.argv[1:5]
A, N = [], []
for l in open(syms):
    a, t, n = l.split(None, 2)
    A.append(int(a, 16)); N.append(n.strip())
txt = open(top).read()
txt = re.sub(r'^kern\.sweet_wake_top:\s*', '', txt)
m = re.search(r'prof (\d+) ms (\d+) slide 0x([0-9a-f]+)', txt)
if not m:
    print(txt); sys.exit('no kern.sweet_wake_top header (kernel without 1310?)')
prof, ms, slide = int(m.group(1)), int(m.group(2)), int(m.group(3), 16)
def sym(x):
    if x == 0:
        return '0'
    u = x - slide
    i = bisect.bisect_right(A, u) - 1
    if i < 0 or u - A[i] > 0x100000:
        return hex(x)
    off = u - A[i]
    return N[i] + ('+0x%x' % off if off else '')
print('kernel %s  slide 0x%x  profiler %s  counted %.1f s' % (os.path.basename(kdir), slide, 'on' if prof else 'OFF', ms / 1000))
sec = max(ms / 1000.0, 0.001)
for l in txt.splitlines():
    f = l.split()
    if len(f) == 7 and f[0].startswith('0x'):
        ev, cont = int(f[0], 16), int(f[1], 16)
        aw, to, ot, tid = int(f[2]), int(f[3]), int(f[4]), f[5]
        bt = [int(x, 16) for x in f[6].split(',')]
        print('%7.1f/s  aw %-7d to %-7d ot %-4d tid %-6s ev %s%s' % ((aw + to + ot) / sec, aw, to, ot, tid, sym(ev),
              ('  cont ' + sym(cont)) if cont else ''))
        print('           <- ' + ' <- '.join(sym(b) for b in bt if b))
    elif not l.startswith('#'):
        print(l)
if os.path.exists(irq):
    t = re.sub(r'^kern\.sweet_irq_top:\s*', '', open(irq).read())
    print('\nIRQs by INTID (SPI n = INTID - 32):')
    for l in t.splitlines():
        f = l.split()
        if len(f) == 2 and f[0].isdigit():
            print('  %4s  %8s  %7.1f/s' % (f[0], f[1], int(f[1]) / sec))
        elif not l.startswith('#'):
            print('  ' + l)
PY
