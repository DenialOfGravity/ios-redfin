# Learnings: metal

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn metal --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-01 12:27 · GPU-01/claude · rsys02 (E44DB69C) · observed
The pinned CoreAnimation plug-in (upstream 2631f5d HakiosMetalCA.m) already turns hardware binning on for every GMEM pass unless metal_gmem_off has bit 16; no extra switch is needed. Since 188fa00d the core logs once if a visibility-stream overflow turns binning off. HM_GMEM=auto's default 8-tile limit keeps full-screen 1125x2436 passes (24-52 tiles of the A620's 512 KB GMEM) in sysmem anyway.
Evidence: HakiosMetalCA.orig.m line 5146; GPU-01 run gpu01-p0-D-nomemless: no 'binning:' notice; render.cpp gmemPlan tiles 24/52 in render_test
