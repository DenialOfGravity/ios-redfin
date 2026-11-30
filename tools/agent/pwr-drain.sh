#!/usr/bin/env bash
# pwr-drain.sh — PWR-03 repeatable battery drain & top-waker sampler (survives USB unplug).
#
# Usage:
#   pwr-drain.sh start [LABEL] [--interval 60] [--duration 0] [--rpmh-sw N] [--chg 0|1] [--no-wake-prof]
#   pwr-drain.sh status
#   pwr-drain.sh stop [LABEL] [--out FILE]
#   pwr-drain.sh analyze LOGFILE [--kernel BUILD_DIR]
#   pwr-drain.sh ab [--secs 180] [--interval 30] [--chg 0]   # plugged screen-off A/B: rpmh_sw=0 vs 3
#
# Phone-side state:
#   /var/tmp/pwr-drain-phone.sh
#   /var/tmp/pwr-drain.pid
#   /var/tmp/pwr-drain-<LABEL>.log
set -euo pipefail

PF=${PF:-/mnt/d/ClaudeProjects/iOS_Pixel5}
PA=${PA:-$HOME/bin/pa}
REMOTE_SCRIPT=/var/tmp/pwr-drain-phone.sh
REMOTE_PID=/var/tmp/pwr-drain.pid
REMOTE_META=/var/tmp/pwr-drain.meta

usage() {
	sed -n '2,14p' "$0"
	exit "${1:-0}"
}

resolve_kdir() {
	local kdir="${1:-}"
	if [ -n "$kdir" ]; then
		case "$kdir" in /*) echo "$kdir" ;; *) echo "$PF/$kdir" ;; esac
		return
	fi
	local lb
	lb=$(cat "$PF/agent/last-boot.txt" 2>/dev/null || cat "$PF/agent/cycle-base.txt" 2>/dev/null || true)
	if [ -n "$lb" ] && [ -f "$PF/$lb/README.txt" ]; then
		local rel
		rel=$(sed -n 's|^kernel[[:space:]]\+\(builds/xnu/[^/[:space:]]*\).*|\1|p' "$PF/$lb/README.txt" | head -1)
		[ -n "$rel" ] && echo "$PF/$rel" && return
	fi
	echo ""
}

deploy_phone_script() {
	"$PA" sh "cat > $REMOTE_SCRIPT <<'EOF'
#!/bin/sh
# Phone-side PWR-03 sampler (detached, survives USB unplug).
LABEL=\"\$1\"
INTERVAL=\"\$2\"
DURATION=\"\$3\"
WAKE_PROF=\"\$4\"
ORIG_CHG=\"\$5\"
ORIG_RPMH_SW=\"\$6\"
LOG=\"/var/tmp/pwr-drain-\${LABEL}.log\"
SCTL=/var/local/bin/sweetctl

cleanup() {
	if [ \"\$WAKE_PROF\" = \"1\" ]; then
		\$SCTL set kern.sweet_wake_prof 0 >/dev/null 2>&1 || true
	fi
	if [ -n \"\$ORIG_CHG\" ]; then
		\$SCTL set kern.sweet_chg \"\$ORIG_CHG\" >/dev/null 2>&1 || true
	fi
	if [ -n \"\$ORIG_RPMH_SW\" ]; then
		\$SCTL set kern.sweet_rpmh_sw \"\$ORIG_RPMH_SW\" >/dev/null 2>&1 || true
	fi
	rm -f $REMOTE_PID
	exit 0
}
trap cleanup INT TERM HUP EXIT

echo \$\$ > $REMOTE_PID
START=\$(/var/local/bin/date +%s)
UUID=\$(\$SCTL get kern.uuid 2>/dev/null || echo unknown)
SW_NOW=\$(\$SCTL get kern.sweet_rpmh_sw 2>/dev/null || echo ?)
CHG_NOW=\$(\$SCTL get kern.sweet_chg 2>/dev/null || echo ?)
{
	echo \"# pwr-drain v1 label=\$LABEL start=\$START interval=\$INTERVAL duration=\$DURATION uuid=\$UUID rpmh_sw=\$SW_NOW chg=\$CHG_NOW wake_prof=\$WAKE_PROF\"
} > \"\$LOG\"

if [ \"\$WAKE_PROF\" = \"1\" ]; then
	\$SCTL set kern.sweet_wake_prof 1 >/dev/null 2>&1 || true
	\$SCTL set kern.sweet_wake_reset 1 >/dev/null 2>&1 || true
fi

IDX=0
while :; do
	NOW=\$(/var/local/bin/date +%s)
	ELAPSED=\$((NOW - START))
	BATT=\$(\$SCTL get kern.sweet_batt 2>/dev/null || echo ?)
	SWST=\$(\$SCTL get kern.sweet_rpmh_sw_state 2>/dev/null || echo ?)
	IPCC=\$(\$SCTL get kern.sweet_ipcc_stats 2>/dev/null || echo ?)
	WLAN=\$(\$SCTL get kern.sweet_wlan_stats 2>/dev/null || echo ?)
	CHG=\$(\$SCTL get kern.sweet_chg 2>/dev/null || echo ?)
	{
		echo \"SAMPLE idx=\$IDX epoch=\$NOW elapsed=\$ELAPSED chg=\$CHG | batt=\$BATT | sw=\$SWST | ipcc=\$IPCC | wlan=\$WLAN\"
		if [ \"\$WAKE_PROF\" = \"1\" ] && [ \"\$IDX\" -gt 0 ]; then
			echo \"WAKE_TOP_BEGIN\"
			\$SCTL get kern.sweet_wake_top 2>/dev/null | /var/local/bin/head -n 10
			echo \"WAKE_TOP_END\"
			echo \"IRQ_TOP_BEGIN\"
			\$SCTL get kern.sweet_irq_top 2>/dev/null | /var/local/bin/head -n 10
			echo \"IRQ_TOP_END\"
			\$SCTL set kern.sweet_wake_reset 1 >/dev/null 2>&1 || true
		fi
	} >> \"\$LOG\"
	IDX=\$((IDX + 1))
	if [ \"\$DURATION\" -gt 0 ] && [ \"\$ELAPSED\" -ge \"\$DURATION\" ]; then
		break
	fi
	/var/local/bin/sleep \"\$INTERVAL\"
done
EOF
/var/local/bin/chmod 755 $REMOTE_SCRIPT" >/dev/null
}

cmd_start() {
	local label="run" interval=60 duration=0 rpmh_sw="" chg="" wake_prof=1
	if [ $# -gt 0 ] && [[ "$1" != --* ]]; then
		label="$1"; shift
	fi
	while [ $# -gt 0 ]; do
		case "$1" in
			--interval) interval="$2"; shift ;;
			--duration) duration="$2"; shift ;;
			--rpmh-sw) rpmh_sw="$2"; shift ;;
			--chg) chg="$2"; shift ;;
			--no-wake-prof) wake_prof=0 ;;
			*) echo "unknown arg: $1" >&2; exit 2 ;;
		esac
		shift
	done

	local running
	running=$("$PA" sh "[ -f $REMOTE_PID ] && kill -0 \$(cat $REMOTE_PID) 2>/dev/null && cat $REMOTE_PID || true")
	if [ -n "$running" ]; then
		echo "pwr-drain already running on phone (pid $running); run 'pwr-drain.sh stop' first" >&2
		exit 1
	fi

	deploy_phone_script
	local orig_chg="" orig_sw=""
	if [ -n "$chg" ]; then
		orig_chg=$("$PA" sh "sweetctl get kern.sweet_chg")
		"$PA" sh "sweetctl set kern.sweet_chg $chg" >/dev/null
	fi
	if [ -n "$rpmh_sw" ]; then
		orig_sw=$("$PA" sh "sweetctl get kern.sweet_rpmh_sw")
		"$PA" sh "sweetctl set kern.sweet_rpmh_sw $rpmh_sw" >/dev/null
	fi

	"$PA" sh "printf '%s\n' '$label' > $REMOTE_META; /bin/sh $REMOTE_SCRIPT '$label' '$interval' '$duration' '$wake_prof' '$orig_chg' '$orig_sw' </dev/null >/dev/null 2>&1 & sleep 1; cat $REMOTE_PID 2>/dev/null || echo failed"
	echo "started pwr-drain label=$label interval=${interval}s duration=${duration}s wake_prof=$wake_prof rpmh_sw=${rpmh_sw:-keep} chg=${chg:-keep}"
	echo "log on phone: /var/tmp/pwr-drain-${label}.log"
}

cmd_status() {
	"$PA" sh "
		if [ -f $REMOTE_PID ] && kill -0 \$(cat $REMOTE_PID) 2>/dev/null; then
			echo \"running pid=\$(cat $REMOTE_PID)\"
		else
			echo 'not running'
		fi
		LBL=\$(cat $REMOTE_META 2>/dev/null || true)
		if [ -n \"\$LBL\" ] && [ -f \"/var/tmp/pwr-drain-\${LBL}.log\" ]; then
			N=\$(/var/local/bin/grep -c '^SAMPLE ' \"/var/tmp/pwr-drain-\${LBL}.log\" 2>/dev/null || echo 0)
			echo \"label=\$LBL samples=\$N\"
			/var/local/bin/grep '^SAMPLE ' \"/var/tmp/pwr-drain-\${LBL}.log\" | /var/local/bin/tail -n 1
		fi
	"
}

cmd_stop() {
	local label="" out=""
	if [ $# -gt 0 ] && [[ "$1" != --* ]]; then
		label="$1"; shift
	fi
	while [ $# -gt 0 ]; do
		case "$1" in
			--out) out="$2"; shift ;;
			*) echo "unknown arg: $1" >&2; exit 2 ;;
		esac
		shift
	done
	if [ -z "$label" ]; then
		label=$("$PA" sh "cat $REMOTE_META 2>/dev/null || echo run")
	fi
	"$PA" sh "
		if [ -f $REMOTE_PID ]; then
			PID=\$(cat $REMOTE_PID)
			kill -TERM \"\$PID\" 2>/dev/null || true
			/var/local/bin/sleep 1
			kill -KILL \"\$PID\" 2>/dev/null || true
			rm -f $REMOTE_PID
		fi
		sweetctl set kern.sweet_wake_prof 0 >/dev/null 2>&1 || true
		sweetctl set kern.sweet_chg 1 >/dev/null 2>&1 || true
	" >/dev/null

	mkdir -p "$PF/logs"
	if [ -z "$out" ]; then
		out="$PF/logs/pwr-drain-${label}-$(date +%Y%m%d-%H%M%S).log"
	fi
	"$PA" sh "cat /var/tmp/pwr-drain-${label}.log" > "$out"
	echo "saved -> $out ($(wc -l < "$out") lines)"
	cmd_analyze "$out"
}

cmd_analyze() {
	local logfile="$1"; shift
	local kdir=""
	while [ $# -gt 0 ]; do
		case "$1" in
			--kernel) kdir="$2"; shift ;;
			*) echo "unknown arg: $1" >&2; exit 2 ;;
		esac
		shift
	done
	kdir=$(resolve_kdir "$kdir")
	local syms=""
	if [ -n "$kdir" ] && [ -f "$kdir/kernel.development.sweet.gz" ]; then
		mkdir -p "$PF/work/syms"
		syms="$PF/work/syms/$(basename "$kdir").nm"
		if [ ! -s "$syms" ]; then
			local tmp
			tmp=$(mktemp -d)
			gzip -dc "$kdir/kernel.development.sweet.gz" > "$tmp/kernel"
			llvm-nm -n --defined-only "$tmp/kernel" 2>/dev/null | awk 'NF==3 && $2!~/[aA]/' > "$syms" || true
			rm -rf "$tmp"
		fi
	fi

	python3 - "$logfile" "$syms" <<'PY'
import bisect, os, re, statistics, sys

logfile, syms = sys.argv[1], sys.argv[2]
A, N = [], []
if syms and os.path.exists(syms):
    for l in open(syms):
        parts = l.split(None, 2)
        if len(parts) == 3:
            A.append(int(parts[0], 16))
            N.append(parts[2].strip())

def sym(addr, slide):
    if addr == 0 or not A:
        return hex(addr) if addr else '0'
    u = addr - slide
    i = bisect.bisect_right(A, u) - 1
    if i < 0 or u - A[i] > 0x100000:
        return hex(addr)
    off = u - A[i]
    return N[i] + (f'+0x{off:x}' if off else '')

hdr = ''
samples = []
wake_agg = {}
irq_agg = {}
wake_sec_total = 0.0
irq_sec_total = 0.0
mode = None
cur_slide = 0
cur_wsec = 0.0
cur_isec = 0.0

for raw in open(logfile, errors='replace'):
    l = raw.strip()
    if l.startswith('# pwr-drain'):
        hdr = l
    elif l.startswith('SAMPLE '):
        m_e = re.search(r'elapsed=(\d+)', l)
        m_b = re.search(r'batt=(\d+)\s+mV\s+([+-]?\d+)\s+mA\s+\(([^)]+)\)', l)
        m_sw = re.search(r'sw=mode=(\d+).*flushes=(\d+).*errs=(\d+).*disp_off=(\d+)', l)
        m_ip = re.search(r'ipcc=irqs=(\d+)\s+mpss_glink=(\d+)\s+adsp_glink=(\d+)\s+adsp_smp2p=(\d+)', l)
        m_wl = re.search(r'wakes\s+(\d+)', l)
        samples.append({
            'elapsed': int(m_e.group(1)) if m_e else 0,
            'mv': int(m_b.group(1)) if m_b else None,
            'ma': int(m_b.group(2)) if m_b else None,
            'plug': m_b.group(3) if m_b else '?',
            'sw_mode': int(m_sw.group(1)) if m_sw else None,
            'flushes': int(m_sw.group(2)) if m_sw else None,
            'errs': int(m_sw.group(3)) if m_sw else None,
            'disp_off': int(m_sw.group(4)) if m_sw else None,
            'ipcc_irqs': int(m_ip.group(1)) if m_ip else None,
            'adsp_glink': int(m_ip.group(3)) if m_ip else None,
            'wlan_wakes': int(m_wl.group(1)) if m_wl else None,
        })
    elif l == 'WAKE_TOP_BEGIN':
        mode = 'wake'
    elif l == 'WAKE_TOP_END':
        mode = None
    elif l == 'IRQ_TOP_BEGIN':
        mode = 'irq'
    elif l == 'IRQ_TOP_END':
        mode = None
    elif mode == 'wake':
        mh = re.search(r'prof (\d+) ms (\d+) slide 0x([0-9a-f]+)', l)
        if mh:
            cur_wsec = int(mh.group(2)) / 1000.0
            cur_slide = int(mh.group(3), 16)
            wake_sec_total += cur_wsec
            continue
        f = l.split()
        if len(f) == 7 and f[0].startswith('0x'):
            ev, cont = int(f[0], 16), int(f[1], 16)
            aw, to, ot = int(f[2]), int(f[3]), int(f[4])
            bt = [int(x, 16) for x in f[6].split(',') if x != '0x0']
            caller = sym(bt[-1], cur_slide) if bt else '0'
            key = (sym(ev, cur_slide), caller)
            prev = wake_agg.get(key, [0, 0, 0])
            wake_agg[key] = [prev[0] + aw, prev[1] + to, prev[2] + ot]
    elif mode == 'irq':
        mh = re.search(r'prof (\d+) ms (\d+)', l)
        if mh:
            cur_isec = int(mh.group(2)) / 1000.0
            irq_sec_total += cur_isec
            continue
        f = l.split()
        if len(f) == 2 and f[0].isdigit():
            irq_agg[int(f[0])] = irq_agg.get(int(f[0]), 0) + int(f[1])

print(hdr)
if not samples:
    print('No samples found.')
    sys.exit(0)

dur = max(samples[-1]['elapsed'] - samples[0]['elapsed'], 1)
mas = [s['ma'] for s in samples if s['ma'] is not None]
mvs = [s['mv'] for s in samples if s['mv'] is not None]
disp_off_n = sum(1 for s in samples if s['disp_off'] == 1)
plugs = sorted(set(s['plug'] for s in samples))
print(f'Samples: {len(samples)} over {dur}s ({dur/60:.1f} min) | disp_off: {disp_off_n}/{len(samples)} | plug: {",".join(plugs)}')
if mas:
    print(f'Battery mA: min={min(mas)} median={statistics.median(mas):.1f} avg={sum(mas)/len(mas):.1f} max={max(mas)} | mV: {mvs[0]} -> {mvs[-1]}')
if samples[0]['flushes'] is not None and samples[-1]['flushes'] is not None:
    print(f'RPMh SW: mode={samples[-1]["sw_mode"]} flushes={samples[0]["flushes"]}->{samples[-1]["flushes"]} errs={samples[-1]["errs"]}')
if samples[0]['ipcc_irqs'] is not None and samples[-1]['ipcc_irqs'] is not None:
    dipcc = samples[-1]['ipcc_irqs'] - samples[0]['ipcc_irqs']
    dadsp = samples[-1]['adsp_glink'] - samples[0]['adsp_glink']
    print(f'IPCC: +{dipcc} irqs ({dipcc/dur:.1f}/s), adsp_glink +{dadsp} ({dadsp/dur:.1f}/s)')
if samples[0]['wlan_wakes'] is not None and samples[-1]['wlan_wakes'] is not None:
    dw = samples[-1]['wlan_wakes'] - samples[0]['wlan_wakes']
    print(f'WLAN: +{dw} wakes ({dw/dur:.1f}/s)')

if wake_agg and wake_sec_total > 0:
    print(f'\nTop kernel_task wakers (total profiled {wake_sec_total:.1f}s):')
    rows = sorted(wake_agg.items(), key=lambda kv: -(kv[1][0] + kv[1][1] + kv[1][2]))[:8]
    for (ev, caller), (aw, to, ot) in rows:
        tot = aw + to + ot
        print(f'  {tot/wake_sec_total:6.1f}/s  (aw={aw} to={to} ot={ot})  ev={ev}  <- {caller}')

if irq_agg and irq_sec_total > 0:
    print(f'\nTop IRQs (total profiled {irq_sec_total:.1f}s):')
    for intid, cnt in sorted(irq_agg.items(), key=lambda kv: -kv[1])[:8]:
        print(f'  INTID {intid:4d} (SPI {intid-32:3d}): {cnt:8d}  ({cnt/irq_sec_total:6.1f}/s)')
PY
}

cmd_ab() {
	local secs=180 interval=30 chg=0
	while [ $# -gt 0 ]; do
		case "$1" in
			--secs) secs="$2"; shift ;;
			--interval) interval="$2"; shift ;;
			--chg) chg="$2"; shift ;;
			*) echo "unknown arg: $1" >&2; exit 2 ;;
		esac
		shift
	done
	local orig_chg orig_sw
	orig_chg=$("$PA" sh "sweetctl get kern.sweet_chg")
	orig_sw=$("$PA" sh "sweetctl get kern.sweet_rpmh_sw")
	trap "\"$PA\" sh 'sweetctl set kern.sweet_wake_prof 0; sweetctl set kern.sweet_chg $orig_chg; sweetctl set kern.sweet_rpmh_sw $orig_sw' >/dev/null 2>&1 || true" EXIT

	for sw in 0 3; do
		echo "=== AB phase: kern.sweet_rpmh_sw=$sw (chg=$chg, ${secs}s screen-off) ==="
		"$PA" sleep >/dev/null
		sleep 2
		cmd_start "ab-sw${sw}" --interval "$interval" --duration "$secs" --rpmh-sw "$sw" --chg "$chg"
		sleep $((secs + 8))
		cmd_stop "ab-sw${sw}"
	done
}

[ $# -ge 1 ] || usage 1
SUB="$1"; shift
case "$SUB" in
	start) cmd_start "$@" ;;
	status) cmd_status "$@" ;;
	stop) cmd_stop "$@" ;;
	analyze) cmd_analyze "$@" ;;
	ab) cmd_ab "$@" ;;
	-h|--help|help) usage 0 ;;
	*) echo "unknown subcommand: $SUB" >&2; usage 2 ;;
esac
