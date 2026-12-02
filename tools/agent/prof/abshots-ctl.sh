#!/bin/bash
# abshots-ctl.sh (GPU-05) KEY V LABEL: noise control for abshots.sh -- one restart with KEY=V and the display linear, then
# two App Library screenshots a few seconds apart (same process, same setting): what differs between them is noise.
export PA_ACTOR=${PA_ACTOR:-GPU-05/claude}
P=~/bin/pa
KEY=$1; V=$2; L=${3:-ctl}
ENV=/var/local/hmetal/env
$P state set $ENV:HM_UBWC_DISPLAY 0 --temp | tail -1
$P state set $ENV:$KEY "$V" --temp | tail -1
$P phone /var/local/bin/sweetctl render >/dev/null 2>&1; sleep 40; $P wake >/dev/null; sleep 3
$P key 3 >/dev/null; sleep 2; $P key 3 >/dev/null; sleep 2
for i in 1 2 3 4 5 6; do $P swipe 900 1200 180 1200 250 >/dev/null; sleep 0.8; done; sleep 3
$P shot "$L-$KEY=$V-applib-a" 2>&1 | grep -oE 'logs/shots/[^ ]+\.png' | head -1
sleep 4
$P shot "$L-$KEY=$V-applib-b" 2>&1 | grep -oE 'logs/shots/[^ ]+\.png' | head -1
$P key 3 >/dev/null
$P revert $ENV:HM_UBWC_DISPLAY | tail -1
