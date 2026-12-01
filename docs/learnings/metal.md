# Learnings: metal

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn metal --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-01 12:27 · GPU-01/claude · rsys02 (E44DB69C) · observed
The pinned CoreAnimation plug-in (upstream 2631f5d HakiosMetalCA.m) already turns hardware binning on for every GMEM pass unless metal_gmem_off has bit 16; no extra switch is needed. Since 188fa00d the core logs once if a visibility-stream overflow turns binning off. HM_GMEM=auto's default 8-tile limit keeps full-screen 1125x2436 passes (24-52 tiles of the A620's 512 KB GMEM) in sysmem anyway.
Evidence: HakiosMetalCA.orig.m line 5146; GPU-01 run gpu01-p0-D-nomemless: no 'binning:' notice; render.cpp gmemPlan tiles 24/52 in render_test

### L2 · 2026-12-01 14:23 · GPU-01/claude · rsys02 (E44DB69C) · observed
On rsys02 (HakiosMetal fb4583c7, 90 Hz, 625 MHz) interaction smoothness is limited by GPU time per frame, not by CPU or scheduling: frames over 11.1 ms sub->gpudone are ~39% of home-page swipes, ~67% of Control Center, ~85% of a warm app open, 0% of the Settings scroll (97% on time). Memless, deferred blits and pool_v2 do not change that share; HM_GMEM=auto,128 + HM_GMEM_UBWC=1 makes page swipes worse (on-time 67 -> 59%).
Evidence: bench-pace.tsv labels gpu01-v4-A..E (3 runs each, 2026-12-01 13:12-14:22); pa benchsum
