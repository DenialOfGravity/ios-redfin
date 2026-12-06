# Learnings: metal

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn metal --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-01 12:27 · GPU-01/claude · rsys02 (E44DB69C) · observed
The pinned CoreAnimation plug-in (upstream 2631f5d HakiosMetalCA.m) already turns hardware binning on for every GMEM pass unless metal_gmem_off has bit 16; no extra switch is needed. Since 188fa00d the core logs once if a visibility-stream overflow turns binning off. HM_GMEM=auto's default 8-tile limit keeps full-screen 1125x2436 passes (24-52 tiles of the A620's 512 KB GMEM) in sysmem anyway.
Evidence: HakiosMetalCA.orig.m line 5146; GPU-01 run gpu01-p0-D-nomemless: no 'binning:' notice; render.cpp gmemPlan tiles 24/52 in render_test

### L2 · 2026-12-01 14:23 · GPU-01/claude · rsys02 (E44DB69C) · observed
On rsys02 (HakiosMetal fb4583c7, 90 Hz, 625 MHz) interaction smoothness is limited by GPU time per frame, not by CPU or scheduling: frames over 11.1 ms sub->gpudone are ~39% of home-page swipes, ~67% of Control Center, ~85% of a warm app open, 0% of the Settings scroll (97% on time). Memless, deferred blits and pool_v2 do not change that share; HM_GMEM=auto,128 + HM_GMEM_UBWC=1 makes page swipes worse (on-time 67 -> 59%).
Evidence: bench-pace.tsv labels gpu01-v4-A..E (3 runs each, 2026-12-01 13:12-14:22); pa benchsum

### L3 · 2026-12-01 15:30 · GPU-01/claude · rsys02 (E44DB69C) · observed
On rsys02 the home screen's heavy frames (whole screen redrawn) are dominated by the CollectionsPoster wallpaper stack drawn first in backboardd's main pass every frame: 4 untextured opaque full-screen fills + Head/Body.HEIC image layers with shadow draws = 9-11.5 ms of a 11-14 ms pass. Every full-screen layer costs ~1.6-2 ms in sysmem on the A620 (hmbench W5-W7, Turnip the same); GMEM makes these passes slower because CA loads the UBWC display surface.
Evidence: logs/hmt/gpu01-prof-1201-1500 (first-14-draw split), -1518 (GMEM forced), hmbench W5-W7 on hm and m2v

### L4 · 2026-12-04 20:41 · GPU-10/antigravity · rgpu10a (E2610C69) · observed
Raising CommandQueue::waiter (hakios.metal.waiter) to QOS_CLASS_USER_INTERACTIVE (upstream 529d602e) moves it from unnamed policy 1 prio 20-31 to prio 37 in tprobe -t backboardd, improving Control Center on-time 81.3->83.6% (p99 88.9->77.8 ms), Settings scroll 98.1->98.8% (lost/s 26.8->14.8 ms/s, thread hitches 6->0, stalls 3->0), and cutting app-close hitches 1/2->0/0.
Evidence: GPU-10: tprobe -t backboardd (rkmv01d & rgpu10a); benchsum gpu10-base vs gpu10-p1p3 (3 runs each, post-respring)

### L5 · 2026-12-06 03:27 · GPU-16/antigravity · rgpu16b (E9E0708E) · observed
Safari partial/blank pages & missing YouTube media controls had TWO linked causes: (1) GPU-11 (613013e3) re-added HM_CA_B3A8=0 to Safari/WebKit from a stale comment, causing WebKit.GPU to draw 'b3a8' alpha tiles as 8-bit BGRA8 on plane 0 with plane 1 A8=0x00 while backboardd (*:HM_CA_B3A8=1) decoded plane 1=0x00 as 100% transparent; (2) SweetSurfaceCoh GPU writes never incremented IOSurface seed (+0xc), so backboardd HM_XR_REUSE=1 kept seed=0 cached and displayed stale/blank xrCopy_ tiles across scrolls and page navigations until Safari was force-closed.
Evidence: rgpu16b live klog [537.215]/[537.816] + SweetSurfaceCoh.cpp:85 + texture.cpp:658
