# GPU-01: Metal performance: eliminate remaining UI/scroll hitches and 90 Hz swap->latch gap

| | |
|---|---|
| State | doing |
| Owner | mcp |
| Branch | `task/GPU-01` (worktree `~/wt/GPU-01`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 / 4/5 |
| Phone use | heavy (A/B benchmarks, hm-trace, visual checks) |
| Owner needed | no (optional eyeball check for UBWC/GMEM visual cleanliness) |
| Depends on | nothing |
| Related | `ui90-ubwc-gmem`, `ui90-memless`, `ui90-ubwcfetch`, `SYS-02` |
| Kernel changes | commits on `task/GPU-01` in `xnu/src` |

## Problem

On the `main` (`rint01` / `rsys02`) baseline with `HakiosMetal.bundle` (`ui90-upstream-port` `fb4583c7`) and 90 Hz direct scanout (`kern.sweet_fb_hz=90`, fixed 625 MHz GPU):

- **UI frame rate plateaus around ~40 fps** (`fpsbench2.tsv` `ui90-upstream-port-p3`: 39.6 fps overall — Pages 41.1, Settings 38.3, CC 39.7). GPU is only **23.8% busy** (6.02 ms/frame), but `swap->latch` averages **15.3 ms**, missing the 11.1 ms 90 Hz vsync budget and snapping to 2-vsync pacing.
- **10–23.4 ms `gem-new` allocation hitches** (`logs/hmt/safv-ts-1126.txt`: 186 allocs = 495.8 ms, 2.67 ms mean, up to 23.4 ms for 2.6–13.8 MB buffers; 282 hitch events). `kern.sweet_gpu_pool_v2` is currently **`0`** (`sweetui90=29` clears bit 1) even though the `io_submap` boot bug was fixed in `16c05a61`, so allocations above `HM_HEAP_MAX_KB` (1 MB) synchronously `ml_io_map` + `bzero` on `backboardd`'s render thread.
- **Full-screen `backboardd` composites run in sysmem** (`fixed_vert_lph_spc+fixed_frag_lph_cph` = 4202.8 ms across 953 `1125x2436` passes @ 4.2–8.7 ms/pass, >90% of GPU time) because `HM_UBWC_DISPLAY=1` scanout targets are refused by `main`'s GMEM path and `HM_GMEM=auto` peak-draw heuristics keep 34-draw passes in sysmem.
- **Unmerged/disabled optimizations:** `ui90-ubwc-gmem` (`HM_GMEM_UBWC=1`, `HM_GMEM_ATEND=1`), `ui90-ubwcfetch` (full fetch barrier on UBWC targets), `ui90-memless` (memoryless attachments), `HM_TEX_CACHE=0` (fixed in `454ed878`/`dcfc5f52`), `HM_UBWC_RT=0`, and `blit` CPU stalls (1.34 ms/call, 26% of `hm` CPU).
- **Active fallbacks (`pa fallback`):** `Maps`, `CollectionsPoster`, and `mediaserverd` are tripped onto `SweetMetal2`.

## Goal

Eliminate `gem-new` allocation spikes, move `backboardd`'s full-screen UBWC composites into GMEM cleanly, cut `swap->latch` toward/below the 11.1 ms 90 Hz budget, and clear remaining `HakiosMetal` crash trips — with zero visual artefacts (CC slider, App Library, dock, Safari, Photos).

## Steps

1. **Part 1 — Eliminate `gem-new` allocation hitches (`kern.sweet_gpu_pool_v2=1` + reuse cache):**
   - Inspect `sweet_gpool.c` and `SweetAccelerator.cpp` (`fReuse[]` 64 MB / 16 slots, `sweet_gpu_pool_v2` runtime toggle).
   - Enable `kern.sweet_gpu_pool_v2=1` live on the phone and A/B benchmark (`fpsbench2` + Safari/UI `hm-trace` or `kern.sweet_gpu_pool_zero` stats) to verify background zeroing eliminates `gem-new` spikes with zero instability.
   - If `pool_v2` is clean, promote `sweet_gpu_pool_v2` default on (or update `sweetui90=31` / kernel default) and tune `fReuse[]` / `HM_RT_CACHE` if >1 MB transient buffers still miss.
2. **Part 2 — Full-screen UBWC composites in GMEM (`ui90-ubwc-gmem` + `ui90-ubwcfetch`):**
   - Port/cherry-pick `1f4308bf` (`HM_GMEM_UBWC`), `360f8e2a` (`HM_GMEM_ATEND`), and `c2eb4bd6` (`ubwcfetch`) onto `task/GPU-01`, build `HakiosMetal.bundle`, and A/B test on `backboardd` (GPU ms/frame, `swap->latch`, visual check of CC/App Library/dock/Safari).
3. **Part 3 — Memoryless attachments (`ui90-memless`):**
   - Bisect `HM_MEMLESS_OFF` bits on the phone to isolate the clean subset and merge.
4. **Part 4 — Audit `blit` CPU stalls (1.34 ms/call), `HM_TEX_CACHE=1`, `HM_UBWC_RT=1` (with `ubwcfetch`), and `swap->latch` gap:**
   - Profile remaining non-GPU `swap->latch` latency and push UI frame pacing past the 11.1 ms 90 Hz threshold.
5. **Part 5 — Triage `Maps` & `CollectionsPoster` `HakiosMetal` crash trips:**
   - Inspect crash reports, fix root causes in `HakiosMetal`, and clear fallback markers.

## Done when

- `kern.sweet_gpu_pool_v2=1` verified stable and `gem-new` hitch spikes eliminated (<1 ms mean, no 10+ ms spikes).
- `backboardd` full-screen UBWC composites running in GMEM with measurably lower GPU ms/frame and `swap->latch`, zero visual artefacts.
- Smoke test passed (10 min, 0 panics, 0 new CRASH lines, display/touch/Wi-Fi/cellular ok) and changes merged into `main`.

## Stop and report if

- `pool_v2=1` triggers GPU faults, visual corruption, or instability.
- `HM_GMEM_UBWC` or `HM_UBWC_RT` introduces CC/dock/App Library visual corruption that cannot be isolated cleanly.

## Result log
- 2026-12-01 01:18 mcp [rsys02 (E44DB69C)]: Brief written and assigned to GPU-01/gemini; starting Part 1 (A/B test kern.sweet_gpu_pool_v2=1 + reuse cache / gem-new hitch elimination).
- 2026-12-01 01:38 mcp [rsys02 (E44DB69C)]: Part 1 complete (Safari HM_TRACE A/B + fpsbench A/B on rsys02): pool_v2=1 cut backboardd Safari scroll encode mean 1.56->0.82 ms (p50 0.72->0.41, p95 2.73->1.85 ms), hm CPU 0.55->0.26 ms, commit->completed 13.65->11.31 ms (p95 33.55->30.68 ms), and gem-new hitch causes 405->223 (-45%, allocs 487->258). Background zeroing offloaded 2055 MB (96.3% clean hits, 82% 2M / 86% 64K aligned, 0 KB leaked, 0 panics). Note: pool peaked at 862/920 MB under heavy Safari churn, causing 27 pool refusals + cache-drain spikes (up to 44.5 ms on 96-256 KB allocs). Part 2 started: ported HM_GMEM_UBWC (8cfedde9), HM_GMEM_ATEND (f25c967a), and ubwcfetch (b3863fcc) onto task/GPU-01; hmetal-mesa build running.
- 2026-12-01 07:41 mcp [rsys02 (E44DB69C)]: Part 2 A/B result (task_GPU-01-b3863fcc09, HM_GMEM=8 + HM_GMEM_UBWC=1 + HM_GMEM_ATEND=1): Safari hm-trace (gpu01-saf-ubwc-gmem.hmt) showed draws>=16 p50 dropped 5.96->3.94 ms (-34%) on 1125x2436, but draw CPU cost rose 4.61->12.93 us/draw from ATEND dual-encoding and full UI fpsbench (gpu01-p2-ubwc-gmem) regressed sharply: 38.8->26.4 fps (pages 36.8->22.8, settings 45.5->31.8, cc 32.7->23.7), GPU ms/fr 7.63->16.11 ms, s2l50 16.46->22.82 ms. Root cause: forcing 8..20-draw low-overdraw 1125x2436 UBWC passes into 1 MiB GMEM adds ~12+ bin UBWC load/store + draw replay overhead (+8.8 ms/fr on Settings). Reverted HM_TRACE, HM_GMEM, HM_GMEM_UBWC, HM_GMEM_ATEND back to manifest defaults (HM_GMEM=auto) and restarted backboardd. Next: either test HM_GMEM_UBWC=1 with HM_GMEM=auto (auto-tuner only picks GMEM for passes that actually win) or move to Part 4 (1.34 ms/call blit CPU stalls, HM_TEX_CACHE=1, swap->latch gap).
- 2026-12-01 08:07 mcp [rsys02 (E44DB69C)]: Part 2 auto-tuner A/B (HM_GMEM=auto,128 + HM_GMEM_UBWC=1): avoided forced-GMEM regression (26.4->36.1 fps, GPU 16.11->8.12 ms/fr) and lifted pages (36.8->39.5) and launch (44.4->51.4), but settings dropped 45.5->36.1 fps (GPU 3.99->4.42 ms, s2l50 15.29->15.90 ms). Reverted HM_GMEM and HM_GMEM_UBWC back to manifest defaults (HM_GMEM=auto). Key finding: even at 3.99 ms/fr GPU time, swap->latch p50 is 15.3 ms (>11.1 ms 90 Hz budget). Moving to Part 4: audit 1.2-1.7 ms/call blit CPU stalls, SweetFramebuffer non-GPU swap->latch latency, and HM_TEX_CACHE=1.
- 2026-12-01 08:18 mcp [rsys02 (E44DB69C)]: Part 4 progress: (1) HM_TEX_CACHE=1 fpsbench A/B (gpu01-p4-texcache1) regressed 38.8->35.8 fps (settings 45.5->39.2, GPU 7.63->8.09 ms/fr, s2l50 16.05 ms); reverted HM_TEX_CACHE=0. (2) Root-caused 1.2-17.7 ms/call blit CPU stalls in c_api.cpp: hakios_metal_cb_copy/fill/blit/blit_rotated/generate_mipmaps called syncAll(cb), stalling backboardd's render thread on Deferrer::drainAll(). Committed deferred blit fix on task/GPU-01 and started hmetal-mesa build.
- 2026-12-01 09:48 mcp [rsys02 (E44DB69C)]: Part 4 A/B + swap->latch audit complete on rsys02 (E44DB69C): (1) Built & tested deferred blits a3532ff129 (0 host test failures): back-to-back fpsbench vs b3863fcc (35.2 fps, 8.19 ms/fr, bbd 32.2%) scored 35.5 fps (+0.3, CC 30.4->34.0 +11.8%, home 39.2->42.7 +8.9%, bbd 31.8%). (2) Isolated 38.8->35.2 fps gap vs 01:24 baseline by reverting to manifest fb4583c7 (36.2 fps, 8.07 ms/fr at 49.8C): ~2.6 fps was uptime/thermal drift and ~1.0 fps (+0.12 ms/fr) is b3863fcc's UBWC fetch barrier. (3) Re-installed a3532ff129 and audited swap->latch via kern.sweet_pace_trace=5: continuous Settings scroll already runs 86.6-87.4 fps (97.5% 1-vsync 11.1 ms, swap->sub 2.0 ms, sub->gpudone 5.1 ms, flip->latch 9.3-9.7 ms pipelined). Home pages (14.4-16.7 ms GPU, 84-116 queued) and CC (19.9-20.8 ms GPU, 128-165 queued, 36-38% busy ticks) are GPU-bound, with secondary CPU tail (slow swap->sub p95 11.0-11.5 ms, CA display thread on little cores 25-40% of ticks). (4) HM_UBWC_RT=1 + b3863fcc on a3532ff129 regressed fpsbench 35.5->34.6 fps (CC GPU only 11.33->11.10 ms); linear CC screenshot (gpu01-ubwcrt1-cc-linear-1201-094427.png) showed no periodic striping; reverted HM_UBWC_RT and HM_UBWC_DISPLAY to manifest defaults. Moving to Part 3 (HM_MEMLESS_OFF bisect).
- 2026-12-01 10:16 mcp [rsys02 (E44DB69C)]: Part 3 (ui90-memless) complete on rsys02 (E44DB69C): tested c4cb5175 on phone: (1) Visual pixel-diff under linear display (HM_UBWC_DISPLAY=0) showed HM_MEMLESS=1, HM_MEMLESS_OFF=0 is clean and pixel-identical to HM_MEMLESS=0 on both Control Center (mean diff 0.19, 0.1% >15 from 1-row auto-brightness shift, 0 striping) and App Library (mean diff 0.02, 0/157950 >15, max 2), so no HM_MEMLESS_OFF bisect sweep was needed. (2) HM_MEMLESS_LOG=1 confirmed 733 memoryless pass classes on backboardd (669 sysmem, 64 gmem eliding memoryless load/store). (3) Back-to-back fpsbench A/B on c4cb5175: HM_MEMLESS=1 scored 35.9 fps (+1.6 fps / +4.7% over HM_MEMLESS=0's 34.3 fps; settings 36.8->41.1 +11.7%, launch 41.7->47.5 +13.9%), whereas HM_MEMLESS=2 regressed to 34.5 fps (forcing skipped-attachment multi-tile home passes into GMEM, home GPU 7.19->9.44 ms/fr). Cherry-picking 0915471a, 9a8c83d2, a8353f39 onto task/GPU-01 and starting combined hmetal-mesa build.
- 2026-12-01 10:31 mcp [rsys02 (E44DB69C)]: Handoff checkpoint from rsys02 (E44DB69C): (1) Cherry-picked ui90-memless commits (fe872414, d4ef9936, e70a2316) onto task/GPU-01 after a3532ff1 (deferred blits) and fixed test merge placement in 2785e3f7. (2) Combined build job-20261201-102401-15683b (task_GPU-01-2785e3f70f) compiled cleanly but failed 1 host unit check in a635 tests: FAIL memless_an_untouched_memoryless_attachment_takes_no_bins at tests/render_test.cpp:8942 (cb->counts().gmemPasses == 1 && now == full.tiles()), likely due to interaction with upstream likely/unplanned attachment narrowing in gmemPlan. (3) Phone still has c4cb5175 installed with temp overrides HM_MEMLESS=1 (HM_MEMLESS_OFF reverted). Releasing phone lock for next session.
- 2026-12-01 11:26 GPU-01/claude [rsys02 (E44DB69C)]: Part 0 (claude): (1) memless test failure root-caused: upstream eff667f7 (0461aebe1) already leaves an untouched attachment out of the bins on frame 0, so frame 0 is lean (24 tiles, not 52); test updated dd101a39, 399/399 a635+a620. (2) The combined build could never have run: memless cherry-pick fe872414 left PHASE2_EDITS unclosed in bench/plugin.py (SyntaxError); fixed 754e7a2e. (3) Correction to the plan: the pinned CA plug-in (2631f5d) ALREADY enables hardware binning by default (set_gmem_binning unless metal_gmem_off&16), so binning was on in the Part 2 tests; the redundant HM_GMEM_BINNING switch was removed, the two new binning host tests kept (a4e84281). (4) 188fa00d: the core now says once when a VSC overflow turns binning off for the queue (it was silent) -- next: check on the phone whether backboardd is still binning. (5) Scheduling audit: CA display/render-server threads and hakios.metal.defer are already steered to the A76s (kern.sweet_ui_bigcore=127, AMP/Edge, SweetCLPC); GPU-01 will not touch scheduling. Build of 754e7a2e running; then Part 0 phone A/B vs fb4583c7.
