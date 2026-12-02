#!/bin/bash
# smoke.sh (GPU-05) LABEL: ~12 min of use after a graphics change -- the v4 bench once, the Metal apps (Photos, Camera,
# Maps, Safari, Settings) opened and closed twice, 15 home-page swipe rounds with Control Center, a sleep/wake; then the
# kernel log's panic/CRASH counts, the Metal fallback list and the processes that must be up.
export PA_ACTOR=${PA_ACTOR:-GPU-05/claude}
P=~/bin/pa
L=${1:-smoke}
t0=$(date +%s)
$P klog --tail 1 2>&1 | grep -iE "panic|crash" | head -2
$P wake >/dev/null 2>&1; sleep 2; $P key 3 >/dev/null 2>&1; sleep 2
$P fpsbench "$L" 2>&1 | grep -v phonelog | tail -1
for r in 1 2; do
	for app in com.apple.mobileslideshow com.apple.camera com.apple.Maps com.apple.mobilesafari com.apple.Preferences; do
		$P sh "openapp $app" >/dev/null 2>&1; sleep 5
		$P swipe 540 1700 540 700 200 >/dev/null 2>&1; sleep 1.5
		$P swipe 540 2335 540 1500 120 >/dev/null 2>&1; sleep 2
	done
done
for i in $(seq 1 15); do
	$P swipe 900 1200 180 1200 250 >/dev/null 2>&1; sleep 0.8; $P swipe 180 1200 900 1200 250 >/dev/null 2>&1; sleep 0.8
	[ $((i % 5)) = 0 ] && { $P swipe 1000 5 1000 1100 250 >/dev/null 2>&1; sleep 1.5; $P swipe 540 2335 540 1200 150 >/dev/null 2>&1; sleep 1.5; }
done
$P sleep >/dev/null 2>&1; sleep 20; $P wake >/dev/null 2>&1; sleep 3; $P key 3 >/dev/null 2>&1; sleep 2
echo "== smoke $L: $(( $(date +%s) - t0 )) s"
$P klog --tail 3 2>&1 | grep -v phonelog | head -6
$P fallback 2>&1 | grep -v phonelog | tail -4
$P sh "for p in backboardd SpringBoard CommCenter wifid mediaserverd; do pgrep -x \$p >/dev/null 2>&1 && echo \"up \$p\" || echo \"DOWN \$p\"; done; /var/local/bin/nettest 2>&1 | tail -2" 2>&1 | grep -v phonelog
