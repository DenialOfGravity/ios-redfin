#!/bin/bash
# phone-agent: lets Claude drive the phone from this WSL session through the shared project folder.
#
# Start once per session, in WSL:   bash ~/ios-redfin/tools/agent/phone-agent.sh
# (asks for your sudo password once, for the USB network; Ctrl-C stops it).
#
# Claude writes one request per file into  $PF/agent/inbox/NAME.req  and
# reads the answer from  agent\outbox\NAME.out. Only the actions below exist; there is no general
# shell. Nothing here flashes anything: images are only ever started from RAM (fastboot boot), and
# the file server has no delete.
#
#   status                     usbipd list, fastboot/adb devices, the phone's USB network
#   attach                     usbipd attach --wsl for the phone (iOS USB Ethernet, fastboot, TWRP adb)
#   netifs                     phone-MAC interfaces, counters, routes; net-use IFC: 192.168.7.1 only on IFC
#   net                        USB network up (192.168.7.1) and the live kernel log -> logs/live-*.txt
#   boot NAME                  fastboot boot NAME/redfin-NAME.img (checked against its .sha256); the phone must be in
#                              fastboot (from iOS: pa to-fastboot first), else it says where the phone is and boots nothing
#   boot-twrp                  fastboot boot twrp-3.7.0_11-0-redfin.img
#   to-fastboot                the running iOS kernel resets into fastboot (flame-cmd.py reboot)
#   adb-to-fastboot            TWRP: adb reboot bootloader
#   fb-info                    fastboot getvar of a few read-only variables (no writes)
#   fb-reboot-bootloader       fastboot reboot bootloader (from the bootloader or fastbootd; no flashing)
#   files VERB ARGS            tools/flame-files.py VERB ARGS   (VERB: put get mkdir read chmod link)
#   poke TEXT                  tools/flame-cmd.py TEXT          (the phone's command server)
#   install-audio NAME         tools/redfin-install-audio.sh NAME
#   fpsbench [LABEL [PA]]     touch-driven UI benchmark (tools/agent/redfin-fpsbench.sh v3) -> one row, logs/fpsbench2.tsv; ≤560 s (TEMP gate)
#   klog [PA]                  the kernel log ring -> logs/klog.txt (tools/agent/klog.py)
#   flash-boot NAME            flash NAME to the current boot slot (the fallback a power press boots and the base new
#                              images build on), then reboot into it and verify. Needs the owner's approval first:
#                              the owner types  pa approve flash-boot NAME  in a terminal (once, 30 min)
#   twrp-pull                  TWRP: /vendor mounted read-only, ADSP + amplifier firmware and the audio
#                              configuration copied to ios-redfin-tree/ios-redfin/recon/fw-adsp
#   twrp-pull-sensors          TWRP: /vendor/etc/sensors, /vendor/dsp, /vendor/etc/acdbdata and /sys/devices/soc0 (read
#                              only) to ios-redfin-tree/ios-redfin/recon/fw-adsp/sensors-*.tar
#   twrp-pull-camera           TWRP: listings of /vendor/lib64/camera and /vendor/etc/camera, and copies (read only) of the
#                              sensor module files (*sensormodule*) and any actuator/OIS/EEPROM/flash files, /vendor/etc/camera,
#                              and the live DT's camera nodes (qcom,cam-sensor@N, qcom,actuator@N, qcom,ois@N, qcom,eeprom@N,
#                              qcom,camera-flash@N), to ios-redfin-tree/ios-redfin/recon/camera. (On redfin the actuator, OIS
#                              and EEPROM data are inside the sensormodule files: tools/redfin-camsensor.py -a.)
#   twrp-pull-qol              TWRP: BT firmware (crbtfw/crnv), CS35L41/rt5514 firmware, /vendor/etc/bluetooth + audio xml,
#                              the persist partition (sensor/camera/audio calibration), camera com.qti.tuned, BT DT nodes -> recon/fw-qol
#   twrp-pull-venus            TWRP: /vendor/firmware/venus.mdt + venus.b0* (read only) -> recon/fw/venus
#   twrp-pull-ipa              TWRP: /vendor/firmware/ipa_fws.* (read only) -> recon/fw/ipa
#   twrp-pull-log              TWRP: the last 8 MiB of userdata (holds the persistent kernel log; read only) -> logs/sweetlog-<time>.bin
#   twrp-sh CMD                TWRP: adb shell CMD (timeout TWRP_SH_TIMEOUT s, default 120). Read-only use only: never mount
#                              userdata/metadata, never wipe/format/write a partition; scratch in /tmp
#   twrp-push LOCAL REMOTE     TWRP: adb push LOCAL to REMOTE under /tmp/ only
#   twrp-get REMOTE LOCAL      TWRP: adb exec-out cat REMOTE > LOCAL (LOCAL relative = under the project folder)
#   git-pull                   git pull in the repo
#   reload                     start this script again (after Claude updated it)
#   ssh-key                    make the key for the phone (~/.ssh/redfin-claude) and put its public half in agent/stage
#   phone CMD                  run CMD on the phone over SSH (dropbear on 192.168.7.2): the phone only, never this PC
#   pull REMOTE LOCAL [gunzip] copy a phone file to the project folder over SSH (cat; size checked against the phone's
#                              toybox stat; the kernel file server only as the fallback); gunzip: also write LOCAL
#                              without .gz decompressed (sweettrace -z traces). Prints MB/s.
#   exp PLAN                   background: tools/agent/exp-run.py PLAN (an A/B experiment, no LLM in the loop; PLAN a
#                              path in the project folder, e.g. agent/exp/x.plan) -> logs/exp-NAME-*/ (summary.tsv, ab.txt)
#   exp-status                 the running/last experiment: alive?, the last lines of its log, its A/B table when done
#   exp-stop                   stop it after the current step (STOP file; the env is restored); exp-kill: at once
#   mkimage NAME KDIR [BASE] [CMDLINE_FILE]
#                              tools/agent/mkimage.py: NAME/redfin-NAME.img = BASE (default r47a) repacked with
#                              KDIR/kernel.development.sweet(.gz) (shim, ADT/GPU firmware, cmdline, AVB salt from BASE;
#                              refuses DO-NOT-BOOT / no COMPILER.txt / no "ISA check ok" / NAME existing)
#
#   cycle NAME SRC [BASE] [CMDLINE_FILE] [settle=S] [-- CHECK]
#                              background, one request per kernel test: build xnu SRC locally (SRC = branch or full
#                              commit; tree:REF = git-tree kernel (xnu-main); or an existing builds/xnu[-tree]/... folder = no build) -> mkimage NAME (BASE default from
#                              agent/cycle-base.txt, '-' = mkimage's default) -> fastboot (to-fastboot if iOS runs) -> boot
#                              NAME -> wait for "phone answers" -> wait S s (default 20) -> klog with the kernel's KLOG_PA
#                              (copy in logs/cycle-NAME-klog.txt, panic/CRASH counts) -> CHECK run on the phone over SSH.
#                              Log logs/cycle-NAME-*.log with the time of every stage; last line "cycle result ok|FAILED".
#                              While it runs, boot/to-fastboot/boot-twrp requests are refused.
#   cycle-status               the running/last cycle, short: alive?, current stage; when done the stage times, result,
#                              klog counts and the CHECK's last 3 lines (<= ~20 lines). cycle-log: the old 30-line tail
#   cycle-wait [S]             block up to S s (default 150, max 170) until the cycle ends, then
#                              print what cycle-status prints. One call instead of several polls.
#   cycle-stop                 stop at the next stage boundary (never inside fastboot boot); cycle-kill: at once
#
# Phone state (tools/agent/state.py + state/redfin.toml in git):
#   state diff [--json]        the phone vs the manifest: drift report (expected last line "state diff: no drift ...")
#   state apply [--dry-run] [--retire]   install exactly the drifted files/flags, set sysctls, restart only the named
#                              processes, re-dump and verify; never reboots or flashes (refused while a cycle runs)
#   state snapshot [LABEL]     dated dump + diff -> state/snapshots/ (+ the line for the status doc)
#   state dump PATH            one raw dump (phone/tools/sweetstate.sh over ssh stdin) -> PATH in the project folder
#   state set KEY VALUE --temp | state revert KEY|all   experiment overrides, recorded in state/temp-overrides.json
#   state put LOCAL REMOTE [MODE] --temp   experiment file install (atomic; old -> REMOTE.st-prev); revert file:REMOTE
#   state promote KEY --manifest FILE      write a temp override into a manifest file (then commit it)
#   state summary | state index | state adopt --out PATH
#                              (manifest: git:main:state/redfin.toml; --manifest X)
#
# sweetmon (live monitor; tools/agent/sweetmon/README.md; dashboard http://localhost:8765/):
#   mon-start / mon-stop / mon-status   the collector (tools/agent/sweetmon/collector.py, log logs/mon/collector.log;
#                              started by itself when the agent starts and when the phone's USB network comes up)
#   mon ARGS                   the collector's API: trace NAME [kdebug|prof] [SECS] [k=v ...] | stop | snap | traces
#                              | wait [SECS] | link usb|wifi|auto | speed [MB] | frames on|off | klog-pa PA | rate MS
#   mon install                files put the newest builds/userland/*/sweetmon -> /var/local/bin/sweetmon 755, the key
#                              agent/sweetmon.key -> /var/local/sweetmon.key (600, ssh), then start `sweetmon -D`
#   netlog-start / netlog-stop / netlog-status   kernel NETLOG receiver (UDP 6666, tools/agent/netlog-rx.py,
#                              50 ms cadence + polled stall/bark dumps -> logs/netlog-*.txt; auto-started by agent)
#   crashdump [LABEL] [--twrp] [--stay-twrp] | list [N] | show [NAME|latest]
#                              save a crash dump bundle -> logs/crashes/LABEL-YYYYMMDD-HHMMSS/ (fastboot getvar,
#                              netlog, sweetmon klog/now/metrics, live tail, boot README, summary.txt; --twrp boots
#                              TWRP from RAM to also rescue UFS sweetlog + pstore before returning to fastboot).
#                              Also triggered automatically when auto_usb sees an unexpected drop into fastboot.
#
# Local builds (tools/agent/localbuild, in WSL as this user, never root; output and logs in builds/):
#   build-env                  what the build host has (cores, memory, disk, toolchain, SDKs)
#   build-apt                  sudo apt-get install the fixed package list below (the only step that uses sudo)
#   build-setup STEP           background: lb.sh setup STEP  (toolchain into ~/redfin-build/toolchain)
#   build TARGET [REF]         background: lb.sh build TARGET REF  (TARGET shim|userland|metal2|hmetal|hmesa|hmetal-mesa|xnu, REF a branch
#                              or commit of DenialOfGravity/ios-flame-redfin, default redfin-qol)
#   build-jobs                 running local builds;   build-kill  stops them all
#   build-diag                 run localbuild/diag.sh (a throwaway inspection script Claude writes; foreground)
set -uo pipefail
. "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/pf-env.sh"	# not $0: train.py sources this via bash -c
T=${T:-$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)}	# tools/agent in the checkout
REPO=${REPO:-$HOME/ios-redfin}
IN=$P/agent/inbox OUT=$P/agent/outbox
mkdir -p "$IN" "$OUT" "$P/logs"
USBIPD=$(command -v usbipd.exe || ls "/mnt/c/Program Files/usbipd-win/usbipd.exe" 2>/dev/null || true)
# The Windows tools first: they see the phone without passing it to WSL (fastboot and TWRP modes).
FB=$(command -v fastboot.exe || command -v fastboot || true)
ADB=$(command -v adb.exe || command -v adb || true)

# PA_LIB=1 (set by tools/agent/pa): load the functions and run() only; no sudo, no background jobs, no loop.
if [ -z "${PA_LIB:-}" ]; then
echo "phone-agent: repo $REPO, fastboot ${FB:-none}, adb ${ADB:-none}, usbipd ${USBIPD:-none}"
sudo -v || { echo "need sudo for the USB network"; exit 1; }
( while sleep 50; do sudo -n true 2>/dev/null || exit; done ) &
KEEP=$!
fi
LIVEPIDF=/tmp/phone-agent-live.pid

live_running() { [ -f $LIVEPIDF ] && kill -0 "$(cat $LIVEPIDF)" 2>/dev/null; }

live_start() {
	live_running && return 0
	local log=$P/logs/live-$(date +%Y%m%d-%H%M%S).txt
	python3 -I -u -c '
import socket, sys
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("0.0.0.0", 5140))
with open(sys.argv[1], "ab") as f:
    while True:
        d, _ = s.recvfrom(65536); f.write(d); f.flush()
' "$log" &
	echo $! > $LIVEPIDF
	echo "live log -> $log"
}

# sweetmon collector (tools/agent/sweetmon/collector.py): one per agent, in the background, restarted by mon-start
MONPIDF=/tmp/phone-agent-mon.pid MON=$T/sweetmon/collector.py
mon_running() { [ -f $MONPIDF ] && kill -0 "$(cat $MONPIDF)" 2>/dev/null; }
mon_start() {
	mon_running && return 0
	[ -f "$MON" ] || return 1
	mkdir -p "$P/logs/mon"
	[ -f "$P/agent/sweetmon.key" ] || python3 -I "$MON" --root "$P" --make-key >/dev/null
	setsid nohup python3 -I "$MON" --root "$P" </dev/null >>"$P/logs/mon/collector.out" 2>&1 &
	echo $! > $MONPIDF
	echo "sweetmon collector pid $! (http://localhost:8765/, log logs/mon/collector.log)"
}

# kernel NETLOG receiver (UDP 6666, tools/agent/netlog-rx.py): lowest-latency kernel log capture (50 ms + polled)
NETLOGPIDF=/tmp/phone-agent-netlog.pid NETLOG=$T/netlog-rx.py
netlog_running() {
	([ -f $NETLOGPIDF ] && kill -0 "$(cat $NETLOGPIDF)" 2>/dev/null) || pgrep -f '^python3.*tools/agent/netlog-rx\.py' >/dev/null 2>&1
}
netlog_start() {
	netlog_running && return 0
	[ -f "$NETLOG" ] || return 1
	setsid nohup python3 -u "$NETLOG" --dir "$P/logs" </dev/null >>"$P/logs/netlog-rx.out" 2>&1 &
	echo $! > $NETLOGPIDF
	echo "netlog-rx pid $! (UDP 6666 -> logs/netlog-*.txt)"
}

intentional_fb_recent() {
	[ -f /tmp/pa-intentional-fb ] || return 1
	local t now; t=$(cat /tmp/pa-intentional-fb 2>/dev/null); now=$(date +%s)
	[[ $t =~ ^[0-9]+$ ]] && [ $((now - t)) -lt 90 ]
}

# In the background, all the time: the iOS USB Ethernet attached to WSL whenever the phone shows it
# (usbipd attach, as after "usbipd attach --wsl" in PowerShell), its address set, the live log running.
# Also detects unexpected drops from iOS -> fastboot and saves a crash dump automatically.
auto_usb() {
	sudo modprobe vhci_hcd 2>/dev/null; sudo modprobe cdc_ether 2>/dev/null
	local seen_ios=0 ios_net=0
	while true; do
		if [ -n "$USBIPD" ]; then
			"$USBIPD" list 2>/dev/null | tr -d '\r' | awk '/^[0-9]+-[0-9]+/ && /1209:0001/ && /Shared|Not attached/ && !/Attached/ {print $1}' | while read -r b; do
				echo "$(date +%T) auto: attaching the phone's USB Ethernet ($b)"
				"$USBIPD" attach --wsl --busid "$b" 2>&1 | tr -d '\r' | head -2
			done
		fi
		# 2026-11-05: a usbipd re-attach leaves the old port's interface behind with the same MAC; only the
		# newest one (highest ifindex) is the live phone, so 192.168.7.1 goes there and off the others
		# (address flush only: "ip link set down" on a dead usbip port hung the agent).
		ifc=; best=-1
		for d in /sys/class/net/*; do
			[[ $(cat "$d/address" 2>/dev/null) == 02:00:5e:77:ee:01 ]] || continue
			i=$(cat "$d/ifindex" 2>/dev/null || echo 0)
			[ "$i" -gt "$best" ] && { best=$i; ifc=${d##*/}; }
		done
		if [ -n "$ifc" ]; then
			for d in /sys/class/net/*; do
				[[ $(cat "$d/address" 2>/dev/null) == 02:00:5e:77:ee:01 ]] || continue
				o=${d##*/}
				[ "$o" = "$ifc" ] && continue
				if ip -4 addr show dev "$o" | grep -q 192.168.7.1/; then
					timeout 5 sudo -n ip addr flush dev "$o"; echo "$(date +%T) auto: $o is stale, address removed"
				fi
			done
			if ! ip -4 addr show dev "$ifc" | grep -q 192.168.7.1/; then
				sudo -n ip addr flush dev "$ifc"; sudo -n ip addr add 192.168.7.1/24 dev "$ifc"; sudo -n ip link set "$ifc" up
				echo "$(date +%T) auto: $ifc up (192.168.7.1)"
			fi
			if [ "$ios_net" = 0 ]; then	# iOS (re)appeared: which kernel is it? (manual boots, resets, power presses)
				if ! P="$P" python3 -I "$T/palock.py" is-locked train 2>/dev/null; then
					P="$P" PA_ACTOR=phone-agent setsid nohup python3 -I "$T/phonelog.py" observe --wait 180 --source agent --quiet \
						>>"$P/logs/phonelog-observe.log" 2>&1 </dev/null &
				fi
			fi
			ios_net=1 seen_ios=1
			live_start
			netlog_start >/dev/null
			mon_start >/dev/null
		elif [ "$seen_ios" = 1 ] && fb_here; then
			seen_ios=0 ios_net=0
			if ! cycle_running && ! intentional_fb_recent; then
				echo "$(date +%T) auto: phone dropped to fastboot -> saving crash dump"
				P="$P" python3 -I "$T/crashdump.py" save auto-fastboot --auto ${PA_AUTO_CRASHDUMP_TWRP:+--twrp} \
					>>"$P/logs/crashdump-auto.log" 2>&1 &
				P="$P" PA_ACTOR=phone-agent python3 -I "$T/phonelog.py" add fastboot-drop --detail "iOS dropped to fastboot by itself; crash dump in logs/crashes" >/dev/null 2>&1
			fi
		fi
		[ -z "$ifc" ] && ios_net=0
		sleep 3
	done
}
if [ -z "${PA_LIB:-}" ]; then
auto_usb &
AUTO=$!
netlog_start
mon_start
trap 'kill $KEEP $AUTO 2>/dev/null; live_running && kill "$(cat $LIVEPIDF)" 2>/dev/null; [ -f $NETLOGPIDF ] && kill "$(cat $NETLOGPIDF)" 2>/dev/null; mon_running && kill "$(cat $MONPIDF)" 2>/dev/null; echo "phone-agent: stopped"; exit 0' INT TERM
fi

attach() {
	[ -n "$USBIPD" ] || { echo "no usbipd.exe"; return 1; }
	"$USBIPD" list | tr -d '\r' | awk '/^[0-9]+-[0-9]+/ && /1209:0001/ && !/Attached/ {print $1}' | while read -r b; do
		echo "attach $b"; "$USBIPD" attach --wsl --busid "$b" 2>&1 | tr -d '\r'
	done
	sleep 3
	"$USBIPD" list | tr -d '\r' | grep -E '1209:0001|18d1:' || echo "(no phone in usbipd list)"
}

net() {
	sudo modprobe vhci_hcd 2>/dev/null; sudo modprobe cdc_ether
	local ifc=
	for _ in $(seq 30); do
		for d in /sys/class/net/*; do
			[[ $(cat "$d/address" 2>/dev/null) == 02:00:5e:77:ee:01 ]] && { ifc=${d##*/}; break 2; }
		done
		sleep 1
	done
	[ -n "$ifc" ] || { echo "no phone USB Ethernet (is it attached?)"; return 1; }
	sudo ip addr flush dev "$ifc"; sudo ip addr add 192.168.7.1/24 dev "$ifc"; sudo ip link set "$ifc" up
	echo "$ifc up"
	ping -c 2 -W 2 192.168.7.2
	live_start
	netlog_start
}

# netifs: every interface with the phone's MAC (a usbipd re-attach can leave a stale one holding 192.168.7.1),
# their counters and the routes; net-use IFC: 192.168.7.1 only on IFC, flushed from the other phone interfaces.
netifs() {
	for d in /sys/class/net/*; do
		[[ $(cat "$d/address" 2>/dev/null) == 02:00:5e:77:ee:01 ]] || continue
		ip -s -4 addr show dev "${d##*/}" 2>/dev/null | head -3
		echo "  rx $(cat $d/statistics/rx_packets) tx $(cat $d/statistics/tx_packets) oper $(cat $d/operstate) carrier $(cat $d/carrier 2>/dev/null)"
	done
	ip route | grep 192.168.7
	ip neigh | grep 192.168.7
}
net_use() {
	[ -e "/sys/class/net/$1" ] || { echo "no interface $1"; return 1; }
	for d in /sys/class/net/*; do
		[[ $(cat "$d/address" 2>/dev/null) == 02:00:5e:77:ee:01 ]] || continue
		[ "${d##*/}" = "$1" ] && continue
		timeout 5 sudo -n ip addr flush dev "${d##*/}"; echo "${d##*/} address flushed"
	done
	sudo -n ip addr flush dev "$1"; sudo -n ip addr add 192.168.7.1/24 dev "$1"; sudo -n ip link set "$1" up
	sudo -n ip neigh flush dev "$1" 2>/dev/null
	echo "$1 up"; ping -c 2 -W 2 192.168.7.2
}

# fastboot.exe / adb.exe (Windows) take Windows paths
winpath() { case $1 in *.exe) wslpath -w "$2";; *) echo "$2";; esac; }

LB=$T/localbuild/lb.sh
BUILD_APT="build-essential pkg-config ninja-build python3 python3-dev python3-venv python3-pip xz-utils libssl-dev
 zlib1g-dev libbsd-dev uuid-dev llvm llvm-dev libclang-dev clang lld device-tree-compiler git patch flex bison bzip2
 cpio rsync curl wget ca-certificates tcsh unifdef cmake mtools lz4 m4 jq file libxml2-dev glslang-tools meson
 libplist-dev libplist-2.0-dev ldid rustup ruby ccache"
lb_bg() {	# KIND ARGS...: start lb.sh detached, log in builds/logs
	# A setsid/nohup child of a one-shot `wsl -e bash -lc` can die with that session (GPU-28: 0-byte log, no build).
	# Prefer a transient unit of the user's systemd manager (WSL keeps it alive), which owns the build outright;
	# fall back to setsid nohup. Either way, check after a second that the build still runs, and say so loudly if not.
	mkdir -p "$P/builds/logs"
	local tag; tag=$(echo "${*:2}" | tr ' /' '__')
	local log=$P/builds/logs/$1-$tag-$(date +%Y%m%d-%H%M%S).log pid= unit= how
	echo "lb_bg $(date +%T): lb.sh $*" >"$log"
	if [ "${PA_LB_NO_SYSTEMD:-}" != 1 ] && command -v systemd-run >/dev/null && systemctl --user is-system-running >/dev/null 2>&1; then
		unit=lb-$1-$(printf %s "$tag" | tr -c 'A-Za-z0-9_.-' '_' | cut -c1-60)-$$
		# the unit starts from the manager's environment, not ours: hand it every exported variable (a build reads
		# switches such as HMETAL_HOST_TESTS or ref overrides from it, as a setsid child inherited them)
		local envs=() v
		for v in $(compgen -e); do
			case $v in BASH_FUNC_*|_|PWD|OLDPWD|SHLVL) continue;; esac
			envs+=(--setenv="$v=${!v}")
		done
		if systemd-run --user --collect --quiet --unit="$unit" --working-directory="$PWD" \
			-p StandardInput=null -p StandardOutput=append:"$log" -p StandardError=append:"$log" \
			"${envs[@]}" bash "$LB" "$@"; then
			pid=$(systemctl --user show -p MainPID --value "$unit" 2>/dev/null); how="systemd unit $unit"
		else unit=; fi
	fi
	if [ -z "$unit" ]; then
		setsid nohup bash "$LB" "$@" </dev/null >>"$log" 2>&1 &
		pid=$!; how="setsid pid $pid"
	fi
	sleep 1
	if [ -n "$unit" ]; then
		systemctl --user is-active -q "$unit" 2>/dev/null || [ "$(systemctl --user show -p Result --value "$unit" 2>/dev/null)" = success ] || \
			{ echo "lb_bg: FAILED: $how ended at once ($(systemctl --user show -p Result --value "$unit" 2>/dev/null)); see ${log#$P/}" >&2; return 1; }
		echo "started $how (pid ${pid:-?}; stop: systemctl --user stop $unit) -> ${log#$P/}"
	else
		kill -0 "$pid" 2>/dev/null || grep -q '' <(tail -n +2 "$log") || \
			{ echo "lb_bg: FAILED: $how is gone and wrote nothing; run lb.sh $* attached instead" >&2; return 1; }
		echo "started $how -> ${log#$P/}"
	fi
}

ok_name() { [[ $1 =~ ^r[0-9a-z]+(-[0-9a-z]+)*$ ]]; }

# u-lab: SSH to the phone (as `phone`), a project-folder path check, the experiment runner's state
PSSH=(ssh -i ~/.ssh/redfin-claude -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=10
	-o LogLevel=ERROR -o BatchMode=yes root@192.168.7.2)
in_p() {	# PATH (absolute or relative to the project folder) -> absolute, only inside the project folder
	local d; case $1 in /*) d=$1;; *) d=$P/$1;; esac
	d=$(realpath -m -- "$d") || return 1
	[[ $d == "$P"/* ]] || { echo "not in the project folder: $1" >&2; return 1; }
	echo "$d"
}
EXPPID=/tmp/phone-agent-exp.pid EXPLOG=/tmp/phone-agent-exp.log
exp_running() { [ -f $EXPPID ] && kill -0 "$(cat $EXPPID)" 2>/dev/null; }
exp_dir() { [ -f $EXPLOG ] && sed -n 's/.* -> \(\/.*\)$/\1/p' "$(cat $EXPLOG)" 2>/dev/null | head -1; }

# cycle: build -> image -> fastboot -> boot -> up -> klog -> check, in the background, one log with stage times
CYCPID=/tmp/phone-agent-cycle.pid CYCLOG=/tmp/phone-agent-cycle.log CYCSTOP=/tmp/phone-agent-cycle.stop
cycle_running() { [ -f $CYCPID ] && kill -0 "$(cat $CYCPID)" 2>/dev/null; }
phone_up() { ping -c 1 -W 2 192.168.7.2 >/dev/null 2>&1; }
# iOS -> fastboot. With USB: the kernel command server (flame-cmd reboot). Without USB (a normal boot from the flashed
# boot slot: ABL leaves the DWC3 off, so iOS is on Wi-Fi only): `sweetctl reboot` over ssh, which lands in fastboot
# while kern.sweet_reboot_fastboot=1 (1640, default).
to_fastboot_any() {
	date +%s > /tmp/pa-intentional-fb
	if phone_up; then (cd "$REPO" && timeout 20 python3 -I tools/flame-cmd.py --wait 2 reboot) 2>&1 | tail -3; return 0; fi
	local w; w=$(curl -s -m 2 localhost:8765/api/now 2>/dev/null | python3 -c 'import json,sys; print(json.load(sys.stdin)["link"].get("wifi_host") or "")' 2>/dev/null)
	w=${w:-${WIFI_HOST:?set WIFI_HOST in ~/.config/ios-redfin/env}}
	ping -c 1 -W 2 "$w" >/dev/null 2>&1 || { echo "to-fastboot: no USB and no answer on Wi-Fi $w"; return 1; }
	echo "to-fastboot: no USB (boot from the flashed slot?): sweetctl reboot over Wi-Fi $w"
	timeout 20 ssh -i ~/.ssh/redfin-claude -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=10 \
		-o LogLevel=ERROR -o BatchMode=yes "root@$w" /var/local/bin/sweetctl reboot >/dev/null 2>&1
	return 0
}
fb_here() { [ -n "$FB" ] && timeout 10 "$FB" devices 2>/dev/null | grep -q fastboot; }
cy_brief() {	# short cycle-status: <= ~20 lines
	[ -f $CYCLOG ] || { echo "no cycle started by this agent"; return 0; }
	local log; log=$(cat $CYCLOG)
	if cycle_running; then
		echo "running: $(grep '^\[.*\] == ' "$log" | tail -1 | sed 's/^\[\(.*\)\] == \(.*\)/stage \2 since \1/') (now $(date +%T))"
		grep -m1 -E 'phone answers|already in fastboot' "$log"
		return 0; fi
	echo "done: ${log#$P/}"
	sed -n '/^stage times:/,$p' "$log" | grep -v '^cycle result' | tr -s ' ' | paste -sd' ' | cut -c1-200
	grep -m1 -E '^klog PA' "$log" | sed 's/ -> [^:]*//'
	grep -E 'panic\(|CRASH' "$log" | grep -v '^klog PA' | head -3 | cut -c1-160
	sed -n '/] == check/,/^(check exit/p' "$log" | grep -v '] == check' | tail -4
	tail -1 "$log"
}
cycle_job() {	# NAME SRC BASE CLFILE SETTLE CHECK   (runs in a background subshell; output -> its log)
	local name=$1 src=$2 base=$3 cl=$4 settle=$5 check=$6 kdir="" t_all t_b n pa blog kl
	t_all=$(date +%s); CUR=""; CST=0; STAGES=()
	cy_stage() { local now; now=$(date +%s)
		[ -n "$CUR" ] && STAGES+=("$(printf '%-9s %5d s' "$CUR" $((now - CST)))")
		CUR=$1; CST=$now; [ -n "$1" ] && echo "[$(date +%T)] == $1"; }
	cy_end() { local cur=$CUR; cy_stage ""; echo; echo "stage times:"; printf '  %s\n' "${STAGES[@]}"
		printf '  %-9s %5d s\n' total $(( $(date +%s) - t_all )); echo "cycle result $1${2:+ ($cur: $2)}"; }
	cy_fail() { cy_end FAILED "$*"; exit 1; }
	cy_stop() { [ -e $CYCSTOP ] && { cy_end stopped "cycle-stop"; exit 0; }; return 0; }
	cy_wait() { local end=$(( $(date +%s) + $1 )); shift; until "$@"; do [ "$(date +%s)" -ge $end ] && return 1; cy_stop; sleep 2; done; }
	echo "cycle $name from $src, base ${base:--}, cmdline ${cl:-from base}, settle $settle s${check:+, check: $check}"

	if [ -d "$P/$src" ]; then kdir=${src%/}; echo "kernel folder given: $kdir (no build)"
	else
		cy_stage build
		local btgt=xnu bref=$src	# SRC tree:REF = REF of the git-tree kernel (xnu-main, xnu/*; target xnu-tree)
		[[ $src == tree:* ]] && { btgt=xnu-tree; bref=${src#tree:}; }
		blog=$P/builds/logs/build-${btgt}_$(echo "$bref" | tr '/' '_')-$(date +%Y%m%d-%H%M%S).log
		echo "log ${blog#$P/}"
		timeout 2400 bash "$LB" build "$btgt" "$bref" </dev/null >"$blog" 2>&1
		tail -1 "$blog" | grep -q '^result ok' || { grep -m8 -i -E 'error|fail' "$blog"; tail -3 "$blog"; cy_fail "build failed: ${blog#$P/}"; }
		kdir=$(sed -n '1s/.* -> \(builds\/xnu[a-z-]*\/[^ ]*\)$/\1/p' "$blog")
		[ -n "$kdir" ] && [ -d "$P/$kdir" ] || cy_fail "no kernel folder named in ${blog#$P/}"
		echo "kernel $kdir"
	fi
	cy_stop

	cy_stage image
	REPO=$REPO timeout 600 python3 -I "$T/mkimage.py" "$name" "$kdir" "${base:--}" ${cl:+"$cl"} 2>&1 | tail -6
	[ -f "$P/$name/redfin-$name.img" ] || cy_fail "mkimage made no image"
	cy_stop

	# HK-05: acquire crash-safe want-train -> train.lock(EX) only once build+image succeeded
	local ldir=${PA_LOCK_DIR:-/tmp/pa-locks}
	mkdir -p "$ldir"
	exec 7>"$ldir/want-train.lock"
	flock -w "${PA_LOCK_WAIT:-900}" 7 || cy_fail "reboot barrier timeout"
	exec 9>"$ldir/train.lock"
	flock -w "${PA_LOCK_WAIT:-900}" 9 || { exec 7>&-; cy_fail "train lock timeout"; }
	exec 7>&-
	printf '{"pid":%d,"task":"cycle","label":"cycle %s","since":%d}\n' "$$" "$name" "$(date +%s)" > "$ldir/train.owner"
	export PA_LOCK_HELD="train:EX" PA_HAVE_LOCK=1 PA_HAVE_SCREEN_LOCK=1
	trap 'rm -f "$ldir/train.owner"; exec 9>&- 2>/dev/null' EXIT

	cy_stage fastboot
	if fb_here; then echo "already in fastboot"
	elif to_fastboot_any; then
		cy_wait 90 fb_here || cy_fail "not in fastboot 90 s after to-fastboot (kernel hung?): the user holds Power + Vol-"
	else
		cy_wait 30 fb_here || cy_fail "phone neither answers (USB or Wi-Fi) nor is in fastboot: the user holds Power + Vol-"
	fi
	cy_stop

	cy_stage boot
	run "boot $name" || cy_fail "fastboot boot failed"

	cy_stage up
	t_b=$(date +%s); n=0
	until phone_up; do
		cy_stop
		[ $(( $(date +%s) - t_b )) -ge 300 ] && cy_fail "no answer 300 s after boot"
		n=$((n + 1))
		if [ $((n % 6)) = 0 ] && [ $(( $(date +%s) - t_b )) -ge 30 ] && fb_here; then
			P="$P" python3 -I "$T/crashdump.py" save "cycle-$name" --auto 2>&1 | tail -8
			cy_fail "the kernel reset into fastboot"
		fi
		sleep 3
	done
	echo "phone answers $(( $(date +%s) - t_b )) s after boot"
	cy_stage verify
	vr=$(P="$P" python3 -I "$T/phonelog.py" observe --wait 120 --source "cycle $name" 2>&1); echo "$vr"
	case $vr in *MISMATCH*|*UNEXPECTED*|*"NOT REBOOTED"*|*"did not answer"*) cy_fail "the phone does not run $name's kernel (pa log)";; esac
	pa=$(grep -o -m1 '0x[0-9a-fA-F]*' "$P/$kdir/KLOG_PA.txt" 2>/dev/null | head -1)
	[ -n "$pa" ] && mon_running && timeout 15 python3 -I "$MON" ctl klog-pa "$pa" >/dev/null 2>&1 || true

	cy_stage settle
	cy_wait "$settle" false || true
	# Re-apply runtime sysctls for any active userspace overlays after reboot
	if [ -d "$P/state/overlays" ]; then
		PHONE_AGENT_INSIDE=1 PF="$P" REPO="$REPO" timeout 60 python3 -I "$T/state.py" overlay sync-post-boot 2>&1 | tail -5 || true
	fi

	cy_stage klog
	if [ -n "$pa" ]; then
		kl=$P/logs/cycle-$name-klog.txt
		(cd "$REPO" && timeout 300 python3 "$T/klog.py" "$pa" --out "$kl" --also-default) 2>&1 | tail -2
		[ -f "$kl" ] && {
			echo "klog PA $pa -> ${kl#$P/}: panic $(grep -c 'panic(' "$kl"), CRASH $(grep -c CRASH "$kl"), watchdog $(grep -c -i watchdog "$kl")"
			grep -m3 -E 'panic\(|CRASH' "$kl" | cut -c1-160; }
	else echo "no KLOG_PA.txt in $kdir: klog skipped"; fi

	# Release train.lock(EX) before running optional user check
	rm -f "$ldir/train.owner"; exec 9>&- 2>/dev/null; unset PA_LOCK_HELD PA_HAVE_LOCK PA_HAVE_SCREEN_LOCK; trap - EXIT

	if [ -n "$check" ]; then
		cy_stage check
		timeout 120 "${PSSH[@]}" "$check" 2>&1 | tail -40; echo "(check exit ${PIPESTATUS[0]})"
	fi
	cy_end ok
}

# Resource-scoped lock routing (HK-05, tools/agent/palock.py):
#   reboot (Class 4): boot flash-boot boot-twrp to-fastboot adb-to-fastboot fb-reboot-bootloader
#   perf   (Class 3): fpsbench
#   screen (Class 2): poke install-audio
#   state  (Class 1): state apply|set|revert|put|overlay
REBOOT_ACTIONS=" boot flash-boot boot-twrp to-fastboot adb-to-fastboot fb-reboot-bootloader "
SCREEN_ACTIONS=" poke install-audio "
run() {	# one request line, routed through palock.py when needed
	local a s; read -r a s _ <<<"$1"
	if [[ $a == state && $s =~ ^(apply|set|revert|put|overlay)$ && -z ${PA_HAVE_SLOCK:-} ]]; then
		P="$P" PA_HAVE_SLOCK=1 python3 -I "$T/palock.py" exec --class state --state -- bash -c '
			T=$1; P=$2; REPO=$3; PA_LIB=1 source "$T/phone-agent.sh" && run_action "$4"
		' _ "$T" "$P" "$REPO" "$1"
		return
	fi
	if [[ $REBOOT_ACTIONS == *" $a "* && "${PA_LOCK_HELD:-}" != *"train:EX"* ]]; then
		P="$P" python3 -I "$T/palock.py" exec --class reboot -- bash -c '
			T=$1; P=$2; REPO=$3; PA_LIB=1 source "$T/phone-agent.sh" && run_action "$4"
		' _ "$T" "$P" "$REPO" "$1"
		return
	fi
	if [[ $a == fpsbench && "${PA_LOCK_HELD:-}" != *"perf:EX"* ]]; then
		P="$P" python3 -I "$T/palock.py" exec --class perf -- bash -c '
			T=$1; P=$2; REPO=$3; PA_LIB=1 source "$T/phone-agent.sh" && run_action "$4"
		' _ "$T" "$P" "$REPO" "$1"
		return
	fi
	if [[ $SCREEN_ACTIONS == *" $a "* && -z ${PA_HAVE_SCREEN_LOCK:-} && -z ${PA_HAVE_LOCK:-} ]]; then
		P="$P" python3 -I "$T/palock.py" exec --class screen -- bash -c '
			T=$1; P=$2; REPO=$3; PA_LIB=1 source "$T/phone-agent.sh" && run_action "$4"
		' _ "$T" "$P" "$REPO" "$1"
		return
	fi
	run_action "$1"
}
run_action() {	# one request line
	read -r act rest <<<"$1"
	case $act in boot|flash-boot|boot-twrp|to-fastboot|adb-to-fastboot|fb-reboot-bootloader)
		[ -z "${IN_CYCLE:-}" ] && cycle_running && { echo "a cycle is using the phone (cycle-status / cycle-stop)"; return 1; };;
	esac
	case $act in
	status)
		[ -n "$USBIPD" ] && "$USBIPD" list | tr -d '\r'
		[ -n "$FB" ] && { echo "fastboot devices:"; timeout 10 "$FB" devices; }
		[ -n "$ADB" ] && { echo "adb devices:"; timeout 10 "$ADB" devices; }
		ip -br addr | grep -E '192\.168\.7\.' || echo "(no phone network)"
		ping -c 1 -W 2 192.168.7.2 >/dev/null && echo "phone answers on 192.168.7.2" || echo "phone not reachable on 192.168.7.2"
		live_running && echo "live log running" || echo "live log not running"
		netlog_running && echo "netlog-rx running (UDP 6666)" || echo "netlog-rx not running";;
	attach) attach;;
	net) net;;
	netifs) netifs;;
	net-use) net_use $rest;;
	boot)
		ok_name "$rest" || { echo "bad name"; return 1; }
		local d=$P/$rest img=$P/$rest/redfin-$rest.img
		[ -f "$img" ] || { echo "no $img"; return 1; }
		(cd "$d" && sha256sum -c "redfin-$rest.sha256" 2>&1 | grep "redfin-$rest.img") || { echo "checksum failed"; return 1; }
		# HK-08: boot needs the phone in fastboot. Running iOS: say so, boot nothing, leave booted.json alone.
		if ! fb_here && phone_up; then
			echo "pa boot $rest: the phone is running iOS (it answers on 192.168.7.2), not in fastboot: nothing was booted."
			echo "To reboot into $rest: pa to-fastboot, then pa boot $rest."
			return 2
		fi
		# (2026-11-30) checked boots: slot-unbootable before/after, the request journaled, kern.uuid verified
		FB="$FB" P="$P" python3 -I "$T/phonelog.py" slot-check --when "before boot $rest"
		local brc; timeout 120 "$FB" boot "$(winpath "$FB" "$img")"; brc=$?
		local where=sent
		if [ $brc != 0 ]; then
			if fb_here; then where=fastboot; elif phone_up; then where=ios; else where=none; fi
		fi
		P="$P" python3 -I "$T/phonelog.py" boot-request "$rest" --rc $brc --where $where
		if [ $brc != 0 ]; then
			case $where in
			fastboot)
				echo "fastboot boot of $rest FAILED (rc $brc): the phone is still in fastboot (journaled)."
				FB="$FB" P="$P" python3 -I "$T/phonelog.py" slot-check --when "after failed boot $rest" --verbose
				echo "A power press now boots the flashed fallback, not $rest: retry pa boot $rest.";;
			ios)
				echo "fastboot boot of $rest FAILED (rc $brc): the phone is running iOS, it never showed up in fastboot (journaled)."
				echo "To reboot into $rest: pa to-fastboot, then pa boot $rest.";;
			*)
				echo "fastboot boot of $rest FAILED (rc $brc): no answer from fastboot or iOS in 120 s (journaled):"
				echo "unplugged, off, or still resetting. pa status shows what USB sees.";;
			esac
			return $brc
		fi
		[ -n "${IN_CYCLE:-}" ] || { P="$P" setsid nohup python3 -I "$T/phonelog.py" observe --wait 300 --source "boot $rest" --quiet \
			>>"$P/logs/phonelog-observe.log" 2>&1 </dev/null 8>&- 9>&- & }	# 8/9: the state/phone lock fds, not inherited
		echo "fastboot boot of $rest sent; its kernel is verified when iOS answers (pa snap, pa log)";;
	flash-boot)	# NAME: owner-approved flash of the boot slot, then a reboot into it, verified
		ok_name "$rest" || { echo "bad name"; return 1; }
		local fimg=$P/$rest/redfin-$rest.img fslot frc i
		[ -f "$fimg" ] || { echo "no $fimg"; return 1; }
		(cd "$P/$rest" && sha256sum -c "redfin-$rest.sha256" 2>&1 | grep "redfin-$rest.img") || { echo "checksum failed"; return 1; }
		P="$P" python3 -I "$T/phonelog.py" use-approval flash-boot "$rest" || return 1
		if ! fb_here; then
			to_fastboot_any || return 1
			for i in $(seq 45); do fb_here && break; sleep 2; done
			fb_here || { echo "not in fastboot 90 s after to-fastboot: the owner holds Power + Vol-"; return 1; }
		fi
		fslot=$(timeout 10 "$FB" getvar current-slot 2>&1 | sed -n 's/^current-slot: *\([ab]\).*/\1/p'); fslot=${fslot:-a}
		timeout 180 "$FB" flash "boot_$fslot" "$(winpath "$FB" "$fimg")"; frc=$?
		P="$P" python3 -I "$T/phonelog.py" add flash-boot --args "boot_$fslot $rest" --rc $frc --detail "owner-approved; image sha256 $(cut -c1-16 "$P/$rest/redfin-$rest.sha256")"
		[ $frc = 0 ] || { echo "flash FAILED (rc $frc): boot_$fslot may hold a partial image; RAM boots work as before (pa boot NAME)"; return $frc; }
		P="$P" python3 -I "$T/phonelog.py" flashed "$rest"
		FB="$FB" P="$P" python3 -I "$T/phonelog.py" slot-check --when "after flash-boot $rest" --verbose
		P="$P" python3 -I "$T/phonelog.py" boot-request "$rest" --rc 0 --via "reboot into the flashed boot_$fslot"
		date +%s > /tmp/pa-intentional-fb
		timeout 30 "$FB" reboot 2>&1 | tail -1
		P="$P" setsid nohup python3 -I "$T/phonelog.py" observe --wait 300 --source "flash-boot $rest" --quiet \
			>>"$P/logs/phonelog-observe.log" 2>&1 </dev/null 8>&- 9>&- &
		echo "boot_$fslot now holds $rest; rebooting into it, verified when iOS answers (pa snap, pa log)";;
	boot-twrp) timeout 120 "$FB" boot "$(winpath "$FB" "$P/twrp-3.7.0_11-0-redfin.img")";;
	to-fastboot) to_fastboot_any;;
	adb-to-fastboot) timeout 20 "$ADB" -d reboot bootloader;;
	fb-info) for v in product current-slot is-userspace battery-voltage battery-soc-ok off-mode-charge unlocked; do timeout 10 "$FB" getvar $v 2>&1 | grep -v -E '^(Finished|Total time)'; done;;
	fb-reboot-bootloader) timeout 30 "$FB" reboot bootloader;;
	files)
		read -r verb args <<<"$rest"
		case $verb in put|get|mkdir|read|chmod|link) ;; *) echo "verb not allowed"; return 1;; esac
		# shellcheck disable=SC2086
		(cd "$REPO" && timeout 300 python3 -I tools/flame-files.py "$verb" $args);;
	poke) (cd "$REPO" && timeout 30 python3 -I tools/flame-cmd.py --wait "${PA_POKE_WAIT:-3}" "$rest");;
	install-audio)
		ok_name "$rest" || { echo "bad name"; return 1; }
		(cd "$REPO" && timeout 300 bash tools/redfin-install-audio.sh "$P/$rest");;
	fpsbench) read -r l pa <<<"$rest"; REPO=$REPO timeout 560 bash "$T/redfin-fpsbench.sh" "${l:-run}" ${pa:-};;
	klog) (cd "$REPO" && timeout 300 python3 "$T/klog.py" $rest);;
	twrp-pull)
		local dst=$P/ios-redfin-tree/ios-redfin/recon/fw-adsp
		mkdir -p "$dst"
		timeout 30 "$ADB" shell 'mount | grep -q " /vendor " || mount -o ro /vendor' ; timeout 10 "$ADB" shell 'mount | grep " /vendor "'
		timeout 120 "$ADB" exec-out 'cd /vendor/firmware && ls adsp* *cs35l41* *.jsn 2>/dev/null | xargs tar cf -' > "$dst/adsp-fw.tar"
		timeout 60 "$ADB" exec-out 'cd /vendor/etc && ls mixer_paths*.xml audio_platform_info*.xml audio_policy*.xml 2>/dev/null | xargs tar cf -' > "$dst/audio-etc.tar"
		ls -la "$dst"; tar tvf "$dst/adsp-fw.tar" | head -40; tar tvf "$dst/audio-etc.tar";;
	twrp-pull-sensors)
		local dst=$P/ios-redfin-tree/ios-redfin/recon/fw-adsp
		mkdir -p "$dst"
		timeout 30 "$ADB" shell 'mount | grep -q " /vendor " || mount -o ro /vendor'
		timeout 120 "$ADB" exec-out 'cd /vendor/etc && tar cf - sensors' > "$dst/sensors-etc.tar"
		timeout 300 "$ADB" exec-out 'cd /vendor && tar cf - dsp' > "$dst/sensors-dsp.tar"
		timeout 120 "$ADB" exec-out 'cd /vendor/etc && tar cf - acdbdata' > "$dst/sensors-acdb.tar"
		timeout 60 "$ADB" exec-out 'cd /sys/devices/soc0 && for f in *; do [ -f "$f" ] && echo "$f=$(cat $f 2>/dev/null)"; done' > "$dst/soc0.txt"
		ls -la "$dst"; tar tf "$dst/sensors-etc.tar" | head -20; tar tf "$dst/sensors-etc.tar" | wc -l; cat "$dst/soc0.txt";;
	twrp-pull-camera)
		local dst=$P/ios-redfin-tree/ios-redfin/recon/camera
		mkdir -p "$dst"
		timeout 30 "$ADB" -d shell 'mount | grep -q " /vendor " || mount -o ro /vendor'
		timeout 60 "$ADB" -d exec-out 'ls -laR /vendor/lib64/camera /vendor/lib/camera /vendor/etc/camera 2>&1' > "$dst/listing.txt"
		timeout 300 "$ADB" -d exec-out 'cd /vendor && find lib64/camera lib/camera -name "*sensormodule*" -o -name "*sensor*.bin" -o -name "*eeprom*" -o -name "*actuator*" -o -name "*flash*.bin" -o -name "*ois*" 2>/dev/null | xargs tar cf -' > "$dst/sensormodules.tar"
		timeout 120 "$ADB" -d exec-out 'cd /vendor/etc && tar cf - camera' > "$dst/etc-camera.tar"
		timeout 60 "$ADB" -d exec-out 'cd /proc/device-tree && find . -type d \( -name "qcom,cam-sensor@*" -o -name "qcom,actuator@*" -o -name "qcom,ois@*" -o -name "qcom,eeprom@*" -o -name "qcom,camera-flash@*" \) 2>/dev/null | xargs tar cf -' > "$dst/dt-camera-nodes.tar"
		ls -la "$dst"; tar tf "$dst/sensormodules.tar" | head -40; tar tf "$dst/dt-camera-nodes.tar" | grep -c . ; wc -l "$dst/listing.txt";;
	twrp-pull-qol)
		# everything the QoL workstreams still need, read only, in one TWRP session -> recon/fw-qol
		local dst=$P/ios-redfin-tree/ios-redfin/recon/fw-qol
		mkdir -p "$dst"
		timeout 30 "$ADB" -d shell 'mount | grep -q " /vendor " || mount -o ro /vendor'
		timeout 30 "$ADB" -d shell 'mkdir -p /mnt/vendor/persist; mount | grep -q " /mnt/vendor/persist " || mount -o ro /dev/block/by-name/persist /mnt/vendor/persist' ; timeout 10 "$ADB" -d shell 'mount | grep -E " /vendor | /mnt/vendor/persist "'
		timeout 120 "$ADB" -d exec-out 'cd /vendor/firmware && ls crbtfw* crnv* *cs35l41* *rt5514* *.wmfw 2>/dev/null | xargs tar cf -' > "$dst/bt-amp-fw.tar"
		timeout 120 "$ADB" -d exec-out 'cd /vendor/etc && tar cf - bluetooth audio_platform_info*.xml mixer_paths*.xml 2>/dev/null' > "$dst/bt-audio-etc.tar"
		timeout 180 "$ADB" -d exec-out 'cd /mnt/vendor/persist && tar cf - --exclude="*.bak" . 2>/dev/null' > "$dst/persist.tar"
		timeout 180 "$ADB" -d exec-out 'cd /vendor/lib64/camera && ls com.qti.tuned* 2>/dev/null | xargs tar cf -' > "$dst/camera-tuned.tar"
		timeout 60 "$ADB" -d exec-out 'cd /proc/device-tree && tar cf - soc/bt_wcn3990 soc/qcom,qup_uart@894000 2>/dev/null' > "$dst/dt-bt.tar"
		timeout 60 "$ADB" -d shell 'ls -la /vendor/firmware | grep -i -E "bt|cr|cs35|rt55|wmfw"; ls -la /mnt/vendor/persist; ls /vendor/etc/bluetooth' > "$dst/listing.txt" 2>&1
		ls -la "$dst"; for t in "$dst"/*.tar; do echo "== $t"; tar tvf "$t" | head -30; done; cat "$dst/listing.txt";;
	twrp-pull-venus)
		# Venus (video) firmware, read only -> recon/fw/venus (never into git)
		local dst=$P/ios-redfin-tree/ios-redfin/recon/fw/venus
		mkdir -p "$dst"
		timeout 30 "$ADB" -d shell 'mount | grep -q " /vendor " || mount -o ro /vendor'
		timeout 120 "$ADB" -d exec-out 'cd /vendor/firmware && tar cf - venus.mdt venus.b0* 2>/dev/null' > "$dst/venus.tar"
		(cd "$dst" && tar xf venus.tar && ls -la && sha256sum venus.mdt venus.b0* | cut -c1-16);;
	twrp-pull-ipa)
		# IPA firmware (cellular data), read only -> recon/fw/ipa (never into git)
		local dst=$P/ios-redfin-tree/ios-redfin/recon/fw/ipa
		mkdir -p "$dst"
		timeout 30 "$ADB" -d shell 'mount | grep -q " /vendor " || mount -o ro /vendor'
		timeout 120 "$ADB" -d exec-out 'cd /vendor/firmware && tar cf - ipa_fws.* 2>/dev/null' > "$dst/ipa.tar"
		(cd "$dst" && tar xf ipa.tar && ls -la && sha256sum ipa_fws.* | cut -c1-16);;
	twrp-sh)
		# 2026-11-20 venus agent: generic TWRP shell (read-only use; see the help line)
		[ -n "$rest" ] || { echo "usage: twrp-sh CMD"; return 1; }
		timeout "${TWRP_SH_TIMEOUT:-120}" "$ADB" -d shell "$rest"; echo "== twrp-sh exit $?";;
	twrp-push)
		local l r; read -r l r <<<"$rest"
		case $r in /tmp/*) ;; *) echo "twrp-push: REMOTE must be under /tmp/"; return 1;; esac
		[ -f "$l" ] || { echo "twrp-push: no $l"; return 1; }
		timeout 120 "$ADB" -d push "$(wslpath -w "$l" 2>/dev/null || echo "$l")" "$r";;
	twrp-get)
		local r l; read -r r l <<<"$rest"
		[ -n "$l" ] || { echo "usage: twrp-get REMOTE LOCAL"; return 1; }
		case $l in /*) ;; *) l=$P/$l;; esac
		mkdir -p "$(dirname "$l")"
		timeout 300 "$ADB" -d exec-out "cat '$r'" > "$l"; ls -la "$l";;
	twrp-pull-log)
		local f=$P/logs/sweetlog-$(date +%Y%m%d-%H%M%S).bin
		local dev bytes skip
		dev=$("$ADB" -d shell readlink -f /dev/block/by-name/userdata | tr -d '\r')
		bytes=$("$ADB" -d shell blockdev --getsize64 "$dev" | tr -d '\r')
		if [ -z "$dev" ] || [ -z "$bytes" ]; then
			echo "twrp-pull-log: failed to query userdata (dev='$dev' bytes='$bytes')" >&2
			return 1
		fi
		skip=$(( bytes / 4096 - 2048 ))
		timeout 120 "$ADB" -d exec-out dd "if=$dev" bs=4096 "skip=$skip" count=2048 2>/dev/null > "$f"
		ls -la "$f"; head -c 8 "$f"; echo;;
	git-pull) (cd "$REPO" && timeout 120 git pull --ff-only);;
	reload) echo "reloading"; RELOAD=1;;
	ssh-key)
		mkdir -p ~/.ssh "$P/agent/stage"; chmod 700 ~/.ssh
		[ -f ~/.ssh/redfin-claude ] || ssh-keygen -q -t ed25519 -N '' -C redfin-claude -f ~/.ssh/redfin-claude
		cp ~/.ssh/redfin-claude.pub "$P/agent/stage/authorized_keys"; cat ~/.ssh/redfin-claude.pub;;
	phone)
		timeout 300 ssh -i ~/.ssh/redfin-claude -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
			-o ConnectTimeout=10 -o LogLevel=ERROR root@192.168.7.2 "$rest";;
	putw)	# putw LOCAL REMOTE MODE: copy one file over Wi-Fi (ssh cat), hmt7
		local l r m; read -r l r m <<<"$rest"
		timeout 300 ssh -i ~/.ssh/redfin-claude -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
			-o ConnectTimeout=10 -o LogLevel=ERROR root@${WIFI_HOST:?set WIFI_HOST in ~/.config/ios-redfin/env} "cat > '$r.tmp' && chmod ${m:-644} '$r.tmp' && mv '$r.tmp' '$r' && wc -c '$r'" < "$l"; echo "local $(wc -c < "$l")";;
	phonew)	# same as phone, over Wi-Fi (fallback when the USB link is down); host from WIFI_HOST (env or ~/.config/ios-redfin/env)
		timeout 300 ssh -i ~/.ssh/redfin-claude -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
			-o ConnectTimeout=10 -o LogLevel=ERROR root@${WIFI_HOST:?set WIFI_HOST in ~/.config/ios-redfin/env} "$rest";;
	pull)
		local src dst gz d size t0 t1 got
		read -r src dst gz <<<"$rest"
		[[ $src =~ ^/[A-Za-z0-9._/+-]+$ && $src != *..* ]] || { echo "REMOTE: an absolute path"; return 1; }
		[ -n "$dst" ] && d=$(in_p "$dst") || { echo "pull: LOCAL must be inside the project folder $P (relative like scratch-NAME/FILE, or absolute under it), got '${dst:-nothing}'"; return 1; }
		mkdir -p "$(dirname "$d")"
		size=$(timeout 30 "${PSSH[@]}" "toybox stat -c %s $src" | tr -d '\r') || true
		[[ $size =~ ^[0-9]+$ ]] || { echo "no $src on the phone (or no ssh)"; return 1; }
		t0=$(date +%s.%N)
		timeout 900 "${PSSH[@]}" "cat $src" > "$d.part"
		got=$(stat -c %s "$d.part")
		if [ "$got" != "$size" ]; then
			echo "ssh gave $got of $size bytes: file server instead"
			(cd "$REPO" && timeout 900 python3 -I tools/flame-files.py get "$src" "$d.part")
			got=$(stat -c %s "$d.part")
			[ "$got" = "$size" ] || { echo "pull failed: $got of $size bytes"; return 1; }
		fi
		t1=$(date +%s.%N)
		mv -f "$d.part" "$d"
		awk -v b="$size" -v t0="$t0" -v t1="$t1" 'BEGIN { s = t1 - t0; printf "pulled %d bytes in %.1f s (%.2f MB/s)\n", b, s, b / 1e6 / (s > 0 ? s : 1e-3) }'
		if [ "$gz" = gunzip ] && [[ $d == *.gz ]]; then
			gzip -dc "$d" > "${d%.gz}" && echo "-> ${d%.gz} ($(stat -c %s "${d%.gz}") bytes)"
		fi;;
	exp)
		exp_running && { echo "an experiment runs already (pid $(cat $EXPPID)): exp-status / exp-stop"; return 1; }
		local plan log; plan=$(in_p "$rest") && [ -f "$plan" ] || { echo "PLAN: a file in the project folder"; return 1; }
		log=$P/logs/exp-run-$(date +%Y%m%d-%H%M%S).log
		REPO=$REPO setsid nohup python3 -I "$T/exp-run.py" "$plan" </dev/null >"$log" 2>&1 &
		echo $! > $EXPPID; echo "$log" > $EXPLOG
		sleep 2; echo "started pid $(cat $EXPPID) -> ${log#$P/}"; head -20 "$log";;
	exp-status)
		[ -f $EXPLOG ] || { echo "no experiment started by this agent"; return 0; }
		exp_running && echo "running (pid $(cat $EXPPID))" || echo "not running"
		echo "log $(cat $EXPLOG)"; tail -n 25 "$(cat $EXPLOG)"
		local xd; xd=$(exp_dir); [ -n "$xd" ] && [ -f "$xd/ab.txt" ] && ! exp_running && cat "$xd/ab.txt";;
	exp-stop)
		exp_running || { echo "not running"; return 0; }
		local xd; xd=$(exp_dir); [ -n "$xd" ] && [ -d "$xd" ] && touch "$xd/STOP" && echo "STOP -> $xd (stops after the current step, then restores the env)";;
	exp-kill)
		exp_running && kill -TERM -- "-$(cat $EXPPID)" 2>/dev/null && echo "killed (env NOT restored: check /var/local/mtl2-env)" || echo "not running";;
	cycle)
		cycle_running && { echo "a cycle runs already (pid $(cat $CYCPID)): cycle-status / cycle-stop"; return 1; }
		local cargs check="" w pos=() settle=20 log
		cargs=${rest%% -- *}; [[ $rest == *" -- "* ]] && check=${rest#* -- }
		for w in $cargs; do case $w in settle=*) settle=${w#settle=};; *) pos+=("$w");; esac; done
		[[ $settle =~ ^[0-9]+$ ]] || { echo "settle=SECONDS"; return 1; }
		[ ${#pos[@]} -ge 2 ] && [ ${#pos[@]} -le 4 ] || { echo "usage: cycle NAME SRC [BASE] [CMDLINE_FILE] [settle=S] [-- CHECK]"; return 1; }
		ok_name "${pos[0]}" || { echo "bad name (rNN...)"; return 1; }
		[ -e "$P/${pos[0]}" ] && { echo "${pos[0]} exists: pick a new name"; return 1; }
		[[ ${pos[1]} =~ ^(tree:)?[A-Za-z0-9._/-]+$ && ${pos[1]} != *..* ]] || { echo "bad SRC"; return 1; }
		if [ -d "$P/${pos[1]}" ] && [[ ${pos[1]} != builds/xnu/* && ${pos[1]} != builds/xnu-tree/* ]]; then echo "SRC folder: builds/xnu/... or builds/xnu-tree/..."; return 1; fi
		local base=${pos[2]:-} cl=${pos[3]:-}
		[ -z "$base" ] && base=$(P="$P" python3 -I "$T/phonelog.py" flashed --name 2>/dev/null)	# the flashed baseline (pa flashed)
		[ -z "$base" ] && [ -f "$P/agent/cycle-base.txt" ] && base=$(head -1 "$P/agent/cycle-base.txt" | tr -d '\r ')
		[ "$cl" = - ] && cl=""
		rm -f $CYCSTOP
		log=$P/logs/cycle-${pos[0]}-$(date +%Y%m%d-%H%M%S).log
		( IN_CYCLE=1; cycle_job "${pos[0]}" "${pos[1]}" "$base" "$cl" "$settle" "$check" ) </dev/null >"$log" 2>&1 &
		echo $! > $CYCPID; echo "$log" > $CYCLOG
		echo "started pid $! -> ${log#$P/}";;
	cycle-status) cy_brief;;
	state)
		[[ $rest =~ ^[A-Za-z0-9._=,:/@\ +-]*$ && $rest != *..* ]] || { echo "bad arguments"; return 1; }
		case $rest in apply*|set*|revert*|put*) cycle_running && { echo "a cycle is using the phone (cycle-status / cycle-stop)"; return 1; };; esac
		# shellcheck disable=SC2086
		(cd "$P" && PHONE_AGENT_INSIDE=1 PF=$P REPO=$REPO timeout 900 python3 -I "$T/state.py" $rest);;
	cycle-log)
		[ -f $CYCLOG ] || { echo "no cycle started by this agent"; return 0; }
		cycle_running && echo "running (pid $(cat $CYCPID))" || echo "not running"
		echo "log $(cat $CYCLOG)"; tail -n 30 "$(cat $CYCLOG)";;
	cycle-wait)
		[ -f $CYCLOG ] || { echo "no cycle started by this agent"; return 0; }
		local lim=${rest:-150} st0 end; [[ $lim =~ ^[0-9]+$ ]] || lim=150; [ "$lim" -gt 170 ] && lim=170
		end=$(( $(date +%s) + lim ))
		while cycle_running && [ "$(date +%s)" -lt $end ]; do sleep 2; done
		cy_brief;;
	cycle-stop)
		cycle_running || { echo "not running"; return 0; }
		touch $CYCSTOP && echo "stops at the next stage boundary";;
	cycle-kill)
		cycle_running || { echo "not running"; return 0; }
		pkill -TERM -P "$(cat $CYCPID)" 2>/dev/null; kill -TERM "$(cat $CYCPID)" 2>/dev/null
		echo "killed (a local build it started keeps running: build-kill)";;
	mon-start) mon_start || echo "no $MON";;
	mon-stop) mon_running && kill "$(cat $MONPIDF)" && rm -f $MONPIDF && echo stopped || echo "not running";;
	mon-status)
		mon_running && echo "collector running (pid $(cat $MONPIDF))" || echo "collector not running"
		mon_running && timeout 20 python3 -I "$MON" ctl status; tail -n 5 "$P/logs/mon/collector.log" 2>/dev/null;;
	netlog-start) netlog_start || echo "no $NETLOG";;
	netlog-stop)
		if [ -f $NETLOGPIDF ] && kill -0 "$(cat $NETLOGPIDF)" 2>/dev/null; then
			kill "$(cat $NETLOGPIDF)" && rm -f $NETLOGPIDF && echo stopped
		elif pkill -f '^python3.*tools/agent/netlog-rx\.py' 2>/dev/null; then
			echo stopped
		else echo "not running"; fi;;
	netlog-status)
		netlog_running && echo "netlog-rx running ($(pgrep -f '^python3.*tools/agent/netlog-rx\.py' | tr '\n' ' '))" || echo "netlog-rx not running"
		[ -f "$P/logs/.netlog-state.json" ] && cat "$P/logs/.netlog-state.json" && echo
		tail -n 5 "$P/logs/netlog-rx.out" 2>/dev/null;;
	crashdump)
		local sub=
		read -r sub _ <<<"$rest"
		case $sub in
		list|show) P="$P" python3 -I "$T/crashdump.py" $rest;;
		save)
			if [[ " $rest " == *" --twrp "* ]]; then
				[ -z "${IN_CYCLE:-}" ] && cycle_running && { echo "a cycle is using the phone (cycle-status / cycle-stop)"; return 1; }
				(
					flock -w "${PA_LOCK_WAIT:-900}" 9 || { echo "phone busy: $(cat /tmp/pa-phone.owner 2>/dev/null)"; exit 75; }
					echo "pid $$/$BASHPID 'crashdump $rest' since $(date +%T)" > /tmp/pa-phone.owner
					P="$P" python3 -I "$T/crashdump.py" $rest
				) 9>>/tmp/pa-phone.lock
			else
				P="$P" python3 -I "$T/crashdump.py" $rest
			fi;;
		*)
			if [[ " $rest " == *" --twrp "* ]]; then
				[ -z "${IN_CYCLE:-}" ] && cycle_running && { echo "a cycle is using the phone (cycle-status / cycle-stop)"; return 1; }
				(
					flock -w "${PA_LOCK_WAIT:-900}" 9 || { echo "phone busy: $(cat /tmp/pa-phone.owner 2>/dev/null)"; exit 75; }
					echo "pid $$/$BASHPID 'crashdump $rest' since $(date +%T)" > /tmp/pa-phone.owner
					P="$P" python3 -I "$T/crashdump.py" save $rest
				) 9>>/tmp/pa-phone.lock
			else
				P="$P" python3 -I "$T/crashdump.py" save $rest
			fi;;
		esac;;
	mon)
		read -r verb args <<<"$rest"
		if [ "$verb" = install ]; then
			local d bin
			d=$(ls -dt "$P"/builds/userland/*/ 2>/dev/null | while read -r x; do [ -f "$x/sweetmon" ] && { echo "$x"; break; }; done)
			[ -n "$d" ] || { echo "no builds/userland/*/sweetmon"; return 1; }
			bin=${d%/}/sweetmon; echo "sweetmon from ${bin#$P/}"
			[ -f "$P/agent/sweetmon.key" ] || python3 -I "$MON" --root "$P" --make-key
			# never over the live file (cs_invalid_page, state/README.md): new name, then mv; the old one -> .pre-mon
			(cd "$REPO" && timeout 300 python3 -I tools/flame-files.py put "$bin" /var/local/bin/sweetmon.st-new 755) || return 1
			timeout 30 "${PSSH[@]}" 'T=/var/local/bin/toybox; cd /var/local/bin && { [ -e sweetmon ] && $T cp -p sweetmon sweetmon.pre-mon; $T mv -f sweetmon.st-new sweetmon && $T ls -l sweetmon; }' || return 1
			timeout 30 "${PSSH[@]}" 'umask 077; cat > /var/local/sweetmon.key; chmod 600 /var/local/sweetmon.key' < "$P/agent/sweetmon.key" || return 1
			timeout 30 "${PSSH[@]}" '/var/local/bin/sweetmon -D </dev/null >/dev/null 2>&1; sleep 1; ls -l /var/local/sweetmon.key'
			echo "key installed, sweetmon -D started"
			return 0
		fi
		[[ $rest =~ ^[A-Za-z0-9._=,:/\ -]+$ ]] || { echo "bad arguments"; return 1; }
		mon_running || mon_start
		# shellcheck disable=SC2086
		timeout 900 python3 -I "$MON" ctl $rest;;
	mkimage)
		[[ $rest =~ ^[A-Za-z0-9._/\ -]+$ && $rest != *..* ]] || { echo "usage: mkimage NAME KERNEL_DIR [BASE] [CMDLINE_FILE]"; return 1; }
		# shellcheck disable=SC2086
		REPO=$REPO timeout 600 python3 -I "$T/mkimage.py" $rest;;
	build-env) timeout 120 bash "$LB" env;;
	build-diag) timeout 170 bash "$LB" diag;;	# runs localbuild/diag.sh: one-off checks while porting a build
	build-apt)
		sudo -n env DEBIAN_FRONTEND=noninteractive apt-get update -q 2>&1 | tail -2
		local have=() p; for p in $BUILD_APT; do
			if apt-cache show "$p" >/dev/null 2>&1; then have+=("$p"); else echo "(no package $p here)"; fi
		done
		timeout 1500 sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends "${have[@]}" 2>&1 | tail -8;;
	build-setup)
		[[ $rest =~ ^[a-z0-9-]+$ ]] || { echo "bad step"; return 1; }
		lb_bg setup "$rest";;
	build)
		read -r tgt ref <<<"$rest"
		[[ $tgt =~ ^(shim|userland|metal2|hmetal|hmesa|hmetal-mesa|xnu|xnu-tree)$ ]] || { echo "TARGET: shim userland metal2 hmetal hmesa hmetal-mesa xnu xnu-tree"; return 1; }
		[[ ${ref:-x} =~ ^[A-Za-z0-9._/-]+$ ]] || { echo "bad ref"; return 1; }
		local dref=redfin-qol; [ "$tgt" = xnu-tree ] && dref=xnu-main	# xnu-tree: the git-tree kernel
		lb_bg build "$tgt" ${ref:-$dref};;
	build-jobs) pgrep -af "localbuild/(lb|build)\.sh" || echo "no local builds running";;
	build-kill)	# lb.sh runs under setsid: its pid is the process group of the whole build
		local k=0; for pid in $(pgrep -f "localbuild/lb.sh"); do kill -TERM -- "-$pid" 2>/dev/null && k=1; done
		[ $k = 1 ] && echo killed || echo "nothing running";;
	*) echo "unknown action: $act"; return 1;;
	esac
}

[ -n "${PA_LIB:-}" ] && return 0
echo "phone-agent: watching $IN (concurrent dispatch enabled)"
while true; do
	for r in "$IN"/*.req; do
		[ -e "$r" ] || continue
		n=$(basename "$r" .req)
		line=$(head -1 "$r" | tr -d '\r')
		rm -f "$r"
		echo "$(date +%T) $n: $line"
		# Only `reload`, `mon-*`, `netlog-*`, `cycle`, `exp` mutate agent-owned PIDs inline; everything else runs concurrently in a subshell
		case $line in
		reload|mon-start|mon-stop|netlog-start|netlog-stop|cycle*|exp*)
			{
				echo "\$ $line"
				run "$line" 2>&1
				echo "== exit $? at $(date +%T)"
			} > "$OUT/$n.tmp"
			mv "$OUT/$n.tmp" "$OUT/$n.out"
			tail -1 "$OUT/$n.out"
			if [ "${RELOAD:-0}" = 1 ]; then
				wait
				kill $KEEP $AUTO 2>/dev/null
				exec bash "$T/phone-agent.sh"
			fi;;
		*)
			(
				{
					echo "\$ $line"
					run "$line" 2>&1
					echo "== exit $? at $(date +%T)"
				} > "$OUT/$n.tmp"
				mv "$OUT/$n.tmp" "$OUT/$n.out"
				tail -1 "$OUT/$n.out"
			) </dev/null & ;;
		esac
	done
	sleep 0.5
done
