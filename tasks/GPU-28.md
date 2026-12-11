# GPU-28: Stutter trace: manual session, full CPU+GPU sweettrace with HM_PERF

| | |
|---|---|
| State | done |
| Owner | GPU-28/claude |
| Branch | `task/GPU-28` (worktree `~/wt/GPU-28`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Kernel changes | commits on `task/GPU-28` in `xnu/src` |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

## Stop and report if

## Result log
- 2026-12-11 19:31 GPU-28/claude [rtr-0060 (A58D607E)]: Recorded 180 s owner session (logs/sessions/gpu28-manual-1211-191732: 12 sweettrace chunks, 48.8 M events, HM_PERF=0xf per-pass GPU, 11 chunk gaps 350-470 ms because the phone sweettrace is v1). Results: 11352 frames at 90 Hz; in gesture animations 1845 of 10593 frames slipped (>= 2 vsyncs). Causes: backboardd frame GPU > 1 vsync 38%, backboardd CPU+GPU serial > 1 vsync 29%, unattributed 21%, app not committing 11%, render CPU 1.4%. GPU at max 625 MHz throughout. 98% passes sysmem; over-budget CBs carry 5.6 full-screen load/store passes (9.2 ms) vs 2.6 (4.2 ms). Big stalls (>50 ms): app launches 0.8-1.5 s CPU-bound in app main thread (Wikipedia 1465 ms with 33 pipeline builds, Weather 1355 ms, Safari 1169 ms), thermal CPU cap 1800 MHz at 75-77 C six times. HM_PERF reverted (pa perf off --restart), no new drift. Next (open): reduce full-screen pass count / bandwidth in backboardd composition (pass merging of back-to-back encoders on the same target, UBWC render targets; GMEM known slower for fb-fetch per GPU-17); check why backboardd CPU encode of frame N+1 does not overlap GPU of frame N; fix pa-session.sh self-lock (needs --no-lock).
- 2026-12-11 20:20 GPU-28/claude [rgpu28c (5C8336AD)]: Replay benchmark (owner asked: a benchmark from their own inputs). task/GPU-28: kernel replay command (sweet_usb.c: replay begin/add/go/stop/status; priority-92 kernel thread at each sample deadline; finger 10 = orientation entry), motion fakes replace the live sensor in sweet_hid_sensor + SWT_MOTION trace of live accel/orientation (so future sessions record rotations); tools touch-replay.py (extract session -> replay file incl. klog-rebuilt gap gestures and orientation; upload/play), replay-bench.py (temp gate, reset: m rot pin, kill/prewarm apps, home page 1 checked with pa ui; pacing ring per app phase -> bench-pace rows in logs/replay-pace.tsv; launch-order fidelity check; optional --trace), frame-causes.py. Booted rgpu28c (task/GPU-28@f0d889bc on base rtr-0060) verified; train boot blocked by HK-07 pre-push (learning added), used pa cycle. Verified: upload 7763 samples/135 packets first try; replay timing late p50/p99/max 50/250/370 us; orientation pin holds Safari portrait with phone on its side (189 live samples dropped). First full run DIVERGED (phone on its side rotated Safari, before the pin) and showed the home phase hidden by bench-pace (renamed homescreen). Next: full run with pin, check fidelity ok, then repeat runs + GMEM A/B; smoke test before merge.
- 2026-12-11 20:46 GPU-28/claude [rgpu28c (5C8336AD)]: Replay benchmark working on rgpu28c (task/GPU-28@f0d889bc kernel, tools @79c67e15). 4 full runs of gpu28-manual (7764 samples, 175 s): timing late p50/p99/max 50/250/<=897 us, every launch that happened within 20 ms of the session. Orientation: pin holds portrait with the phone on its side (sweet_hid_sensor drops live accel/orientation while a fake holds; 189 dropped in the test). Fork: the Spotify segment (39-62 s): the session answered a SpringBoard-hosted prompt over Spotify (SpringBoard front 52-56 s, tap 56.06 to SpringBoard) that replays do not get; 2 of 3 pinned runs then miss Settings at 60.7 s and run one home page off. replay-bench now cuts a run at the segment before its first missing launch (phase diverged). Baseline base (3 runs, logs/replay-pace.tsv): homescreen 84.3% on-time, 2.5 hitch/100, gpu p50/p95 5.4/12.4 ms; mobilesafari 81.8%. Old pace rows backed up in logs/replay-pace.tsv.bak-gpu28. Next: owner may record a new session on this kernel (rotations traced as MOTION, fewer network/prompt forks); GMEM A/B with replay-bench; 10-min smoke test before merging (kernel touches the sensor path).
- 2026-12-11 21:27 GPU-28/claude [rgpu28c (5C8336AD)]: Replay bench complete with popup handling: session prompt taps (Spotify notification request, g55 Allow) leave the stream and are answered at the session moment when the alert shows (exact: tapped 51.8 s = session); stray alerts dismissed 2 s into app phases (ab_sys: App Store notification alert -> Don't Allow). Runs base2-210xxx and ab_sys matched all 8 launches. GMEM A/B (one run each, after a render restart each; ab_gmem diverged at 96.2 s so compared over 0-96 s): homescreen 84.4 -> 72.2 % on-time, gpu>vs 9.8 -> 31.0 %, GPU p50 6.1 -> 8.5 ms; Safari 82.1 -> 74.1; Settings 94.3 -> 71.8: GMEM covered + UBWC rejected again, now with binning. Flags reverted, render restarted, state diff unchanged (drift 12 as before the task). NTKFaceSnapshotService crashed twice in ab_sys (sig 6) and is on the SweetMetal2 fallback (pa fallback). Phone on rgpu28c (verified). Next: smoke test + merge task/GPU-28 (kernel replay + sensor gate) on owner OK; stutter work: reduce full-screen sysmem passes in backboardd.
- 2026-12-11 22:40 GPU-28/claude [rgpu28c (5C8336AD)]: merged: task/GPU-28 (fd5503b4) into main (f7f01622). Kernel (replay command, motion fake gate in sweet_hid_sensor, SWT_MOTION) booted verified as rgpu28c (f0d889bc, kern.uuid 5C8336AD), up 2 h 20 min with ~10 replay runs; smoke: panic 0, no CRASH in the last 10 min (earlier sig 6 aborts of NTKFaceSnapshotService/backupd are a family seen on an older boot, klog-1796941049), Wi-Fi nettest HTTPS 200, CommCenter up, modem link 2 / boot 3, sensors posting (orient 18, drops 0), display/touch (pa ui). Tools: touch-replay.py, replay-bench.py, frame-causes.py, docs/redfin/replay-bench.md. Follow-ups: GPU-30 (switches/policy, other agent), GPU-31 (sysmem render efficiency + tooling debt), GPU-29 (independent analyses). Left on the phone: NTKFaceSnapshotService on the SweetMetal2 fallback (pa fallback clear NTKFaceSnapshotService to undo). Not pushed.
