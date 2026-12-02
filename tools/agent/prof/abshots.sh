#!/bin/bash
# abshots.sh (GPU-05) KEY "A B .." [LABEL]: pixel check of an env switch. The display surface is made linear for the run
# (HM_UBWC_DISPLAY=0, temp: a compressed one cannot be read raw), then per value of /var/local/hmetal/env:KEY a render-
# server restart and screenshots of home page 1, Control Center and the App Library (logs/shots/LABEL-KEY=V-*.png), and
# at the end both put back (pa revert) and the server restarted. Compare: abshots-diff.py.
export PA_ACTOR=${PA_ACTOR:-GPU-05/claude}
P=~/bin/pa
KEY=$1; VALS=$2; L=${3:-ab}
ENV=/var/local/hmetal/env
$P state set $ENV:HM_UBWC_DISPLAY 0 --temp | tail -1
for v in $VALS; do
	$P state set $ENV:$KEY "$v" --temp | tail -1
	$P phone /var/local/bin/sweetctl render >/dev/null 2>&1; sleep 40; $P wake >/dev/null; sleep 3
	$P key 3 >/dev/null; sleep 2; $P key 3 >/dev/null; sleep 2                     # home page 1
	$P shot "$L-$KEY=$v-home" 2>&1 | grep -E '\.png' | head -1
	$P swipe 540 2335 540 1200 150 >/dev/null; sleep 3                                  # Control Center
	$P shot "$L-$KEY=$v-cc" 2>&1 | grep -E '\.png' | head -1
	$P swipe 540 2335 540 1500 120 >/dev/null; sleep 2; $P key 3 >/dev/null; sleep 2
	for i in 1 2 3 4 5 6; do $P swipe 900 1200 180 1200 250 >/dev/null; sleep 0.8; done; sleep 2   # App Library
	$P shot "$L-$KEY=$v-applib" 2>&1 | grep -E '\.png' | head -1
	$P key 3 >/dev/null; sleep 2
done
$P revert $ENV:HM_UBWC_DISPLAY | tail -1
