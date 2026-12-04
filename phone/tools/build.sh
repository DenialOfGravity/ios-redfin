#!/bin/bash
# Build the on-phone tools into out/ with work/userland/bin/ios-cc, signed ad hoc (with NAME-ents.plist when
# there is one). Install one: python3 tools/flame-files.py put phone/tools/out/NAME /var/local/bin/NAME 755
# (usage is at the top of each source):
#   psx      processes without /proc; psx -k NAME kills     pstack   PID: thread backtraces (tools/legacy/flame-profile.py)
#   tprobe   clocks, timed waits, and per-process thread scheduling/QoS (-t NAME|PID)
#   tsample  PID|NAME [SAMPLES] [INTERVAL_US] [THREAD]: Mach stack-sampling profiler
#   pvm      PID [TOP]: footprint, compressed, regions by VM tag (resident/dirty/compressed) and the largest regions
#   openapp  BUNDLE_ID [URL]: launch an app                   lsreg    LaunchServices registration (no uicache)
#   netsvc   SystemConfiguration network service for an IF    nettest  DNS, TCP, then HTTPS
#   oslog    stream the unified log                           prefs    CFPreferences read/write (no defaults)
#   oslogshow FROM_EPOCH TO_EPOCH [-l] [PROC...]: the persisted unified log (log show), e.g. a past cold boot
#   sctl     NAME [INT|0xHEX|STRING]: read/write a sysctl (strings of any length)
#   pdptest  list | ping N [COUNT]: pdp_ip interfaces of xnu 1075 and its loopback self-test
#   autolock get|never|SECONDS: Settings > Auto-Lock (ManagedConfiguration maxInactivity), for benches
#   imgtest  does ImageIO decode real pixels (HEIC: no)       membw    CPU memory bandwidth
#   sweettrace  kdebug trace (sched, IPC, 0994 display/GPU events) for tools/agent/sweet-trace.py
#   sweetstate  state-dump helper: all kern.sweet_* sysctls, process start times, mapped bundles (tools/agent/state.py)
#   sweetmon    monitor daemon: samples, klog tail, kdebug traces over TCP 5150 (docs/redfin/sweetmon.md)
#   expt, exq, runmigrator: one-off probes of ExtensionFoundation and DataMigration (runmigrator needs
#   com.apple.migrationpluginwrapper's entitlements, not in git)
set -euo pipefail
cd "$(dirname "$0")"
CC=../../work/userland/bin/ios-cc
mkdir -p out
build() {	# NAME SOURCE [FLAGS...]
	local name=$1 src=$2
	shift 2
	$CC -O2 -Wall "$@" -o "out/$name" "$src"
	if [ -f "$name-ents.plist" ]; then
		codesign -f -s - --entitlements "$name-ents.plist" "out/$name"
	else
		codesign -f -s - "out/$name"
	fi
}
# SweetControl.app + sweetctl (ws-n-ctl): first, so a failing tool below (set -e) cannot skip it
sh ../sweetctl/build.sh || echo "WARN phone/sweetctl build failed"
for c in membw pstack pvm psx sweettrace simpin sctl tprobe tsample; do build $c $c.c; done
# sweetstate: helper of the state dump (phone/tools/sweetstate.sh; tools/agent/state.py); optional, so it cannot fail the build
build sweetstate sweetstate.c || echo "WARN sweetstate failed"
for m in autolock expt exq nettest openapp oslog oslogshow prefs runmigrator xtrafetch; do build $m $m.m -fobjc-arc -framework Foundation; done
build imgtest imgtest.m -fobjc-arc -framework Foundation -framework ImageIO -framework CoreGraphics
build lsreg lsreg.m -fobjc-arc -framework Foundation -framework MobileCoreServices
build ipainstall ipainstall.m -fobjc-arc -framework Foundation -framework MobileCoreServices
build netsvc netsvc.m -fobjc-arc -framework Foundation -framework SystemConfiguration
build memwarn memwarn.c
build sctl sctl.c
build surfinuse surfinuse.c -framework IOSurface -framework CoreFoundation
build pdptest pdptest.c
build pmem pmem.c
build pmemsnap pmemsnap.c
build a2s a2s.c
build sweetmon sweetmon.c lz4/lz4.c -DSWEETMON_VERSION="\"$(git rev-parse --short HEAD 2>/dev/null || date +%F)\""
build imgdump imgdump.c -lobjc
ls -l out
# Venus hardware video (redfin track V, off unless /var/local/venus.on): its own build, copies into the userland output
sh ../video/build.sh || echo "WARN phone/video build failed"
# qseeprobe (ws-qsee-a): read-only QSEE queries over /dev/pmem PMEM_SMC; host whitelist test inside
sh ../qsee/build.sh || echo "WARN phone/qsee build failed"
# sweetfpcd (ws-fpcd-a): FPC fingerprint TA daemon for SweetMesa, on qsee_lib
sh ../fpc/build.sh || echo "WARN phone/fpc build failed"

# STR-06: on-device FairPlay decrypt -> ad-hoc bundle re-sign -> IPA install
build sweetfpdecrypt sweetfpdecrypt.c
build sweetadhocsign sweetadhocsign.m -fobjc-arc -framework Foundation
build sweetipa sweetipa.m -fobjc-arc -framework Foundation -lz
