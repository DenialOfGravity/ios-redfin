#!/bin/bash
# GPU-01 per-pass profile: HM_TRACE=2 + draw timestamps, a ring dump before/after each scene, pulled to OUT
export PA_ACTOR=GPU-01/claude
cd ~/ios-redfin || exit 1
OUT=${OUT:-/mnt/d/ClaudeProjects/iOS_Pixel5/logs/hmt/gpu01-prof-$(date +%m%d-%H%M)}
mkdir -p "$OUT"
ENV=/var/local/hmetal/env
EXTRA=${EXTRA:-}
c() { pa "$@" >/dev/null 2>&1; }
dump() { pa sh "touch /var/local/hmetal/ca/trace-go" >/dev/null 2>&1; sleep 2; echo "dump $1 $(date +%s)" >> "$OUT/marks.txt"; }
pa state set $ENV:HM_TRACE 2 --temp | tail -1
pa state set $ENV:HM_TRACE_DRAW_TS 1 --temp | tail -1
pa state set $ENV:HM_TRACE_RING_KB 32768 --temp | tail -1
for kv in $EXTRA; do pa state set "$ENV:${kv%%=*}" "${kv#*=}" --temp | tail -1; done
pa sh 'rm -f /var/local/hmetal/trace/backboardd-*.hmt; sweetctl render' >/dev/null 2>&1
sleep 60; c wake; sleep 2; c key 3; sleep 15
# warm-up: Settings once (so the later launch is warm), home
c swipe 900 1200 180 1200 250; sleep 1.5; c tap 914 290; sleep 3; c swipe 540 2335 540 1500 120; sleep 2
c key 3; sleep 2
dump pre-pages
for i in 1 2 3; do c swipe 900 1200 180 1200 250; sleep 0.8; c swipe 180 1200 900 1200 250; sleep 0.8; done
sleep 1; dump pages
c swipe 900 1200 180 1200 250; sleep 1.5
dump pre-open2
c tap 914 290; sleep 2.5
dump open2
c swipe 540 2335 540 1500 120; sleep 1.5
dump close
c key 3; sleep 1.5
dump pre-cc
for i in 1 2 3; do c swipe 1000 5 1000 1100 250; sleep 1.5; c swipe 540 2335 540 1200 150; sleep 1.5; done
dump cc
pa sh 'ls /var/local/hmetal/trace/' 2>&1 | tail -12
for f in $(pa sh 'ls /var/local/hmetal/trace/' 2>/dev/null | grep -E '^backboardd-[0-9]+-[0-9]+\.hmt$'); do
	pa get "/var/local/hmetal/trace/$f" "$OUT/$f" >/dev/null 2>&1
done
ls -la "$OUT"
for k in HM_TRACE HM_TRACE_DRAW_TS HM_TRACE_RING_KB $(for kv in $EXTRA; do echo "${kv%%=*}"; done); do pa revert "$ENV:$k" 2>&1 | tail -1; done
pa sh 'sweetctl render' >/dev/null 2>&1; sleep 60; c wake; sleep 2; c key 3
echo "OUT=$OUT"
