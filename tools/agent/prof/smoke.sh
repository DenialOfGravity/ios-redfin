#!/bin/bash
# smoke.sh (GPU-05) LABEL: ~12 min of use after a graphics change -- the v4 bench once, the Metal apps (Photos, Camera,
# Maps, Safari, Settings) opened and closed twice, 15 home-page swipe rounds with Control Center, a sleep/wake; then the
# kernel log's panic/CRASH counts, the Metal fallback list and the processes that must be up.
export PA_ACTOR=${PA_ACTOR:-GPU-05/claude}
PA=${PA_BIN:-$HOME/bin/pa}	# not P: pa reads P (the project folder) from the environment
L=${1:-smoke}
t0=$(date +%s)
$PA klog --tail 1 2>&1 | grep -iE "panic|crash" | head -2
$PA wake >/dev/null 2>&1; sleep 2; $PA key 3 >/dev/null 2>&1; sleep 2
$PA fpsbench "$L" 2>&1 | grep -v phonelog | tail -1
for r in 1 2; do
	for app in com.apple.mobileslideshow com.apple.camera com.apple.Maps com.apple.mobilesafari com.apple.Preferences; do
		$PA sh "openapp $app" >/dev/null 2>&1; sleep 5
		$PA swipe 540 1700 540 700 200 >/dev/null 2>&1; sleep 1.5
		$PA swipe 540 2335 540 1500 120 >/dev/null 2>&1; sleep 2
	done
done
for i in $(seq 1 15); do
	$PA swipe 900 1200 180 1200 250 >/dev/null 2>&1; sleep 0.8; $PA swipe 180 1200 900 1200 250 >/dev/null 2>&1; sleep 0.8
	[ $((i % 5)) = 0 ] && { $PA swipe 1000 5 1000 1100 250 >/dev/null 2>&1; sleep 1.5; $PA swipe 540 2335 540 1200 150 >/dev/null 2>&1; sleep 1.5; }
done
$PA sleep >/dev/null 2>&1; sleep 20; $PA wake >/dev/null 2>&1; sleep 3; $PA key 3 >/dev/null 2>&1; sleep 2
echo "== smoke $L: $(( $(date +%s) - t0 )) s"
$PA klog --tail 3 2>&1 | grep -v phonelog | head -6
$PA fallback 2>&1 | grep -v phonelog | tail -4
$PA sh "for p in backboardd SpringBoard CommCenter wifid mediaserverd; do /var/local/bin/psx 2>/dev/null | grep -q \" \$p\$\" && echo \"up \$p\" || echo \"DOWN \$p\"; done; /var/local/bin/nettest 2>&1 | tail -2" 2>&1 | grep -v phonelog
