# GPU-03: Static-prefix reuse and hidden-draw removal for CoreAnimation's full-screen passes (the wallpaper stack)

| | |
|---|---|
| State | done |
| Owner | GPU-03/claude |
| Branch | `task/GPU-03` (worktree `~/wt/GPU-03`) |
| Priority | tier 1 of 4 (the next GPU task after GPU-01) |
| Value / complexity | 5/5 / 4/5 |
| Phone use | heavy (profiles, v4 bench A/B, pixel diffs) |
| Owner needed | no |
| Depends on | GPU-01 merged (its result is the baseline: HakiosMetal `188fa00d` + `HM_MEMLESS=1`) |
| Related | GPU-01 (profile and verdicts), GPU-02 (bench v4), DSP-01 (the display-side alternative) |
| Kernel changes | none expected (HakiosMetal core + plug-in: `phone/hmetal`) |

## Problem

GPU-01 (2026-12-01, rsys02, HakiosMetal `188fa00d` + `HM_MEMLESS=1`, 90 Hz, GPU fixed at 625 MHz) found that UI
smoothness is limited by GPU time per frame, and pinned down where it goes (`tasks/GPU-01.md`, Report "Per-pass
profile"; `logs/hmt/gpu01-prof-1201-1500`; tools in `tools/agent/prof/` on `task/GPU-01`):

- Interaction frames whose GPU time (`sub->gpudone`) exceeds one vsync: home pages ~40%, Control Center ~67%, a warm
  app open ~75-85%; Settings scroll 0% (97-98% on time). v4 bench on the GPU-01 result: pages ~70% on time, CC ~55%,
  warm open ~40%.
- Frames are bimodal. Light ones redraw CA's dirty rectangle (~1 ms). Heavy ones redraw the whole screen, and in them
  backboardd's main 1125x2436 pass starts with the **CollectionsPoster wallpaper stack**: 4 untextured, opaque
  full-screen fills (`com.apple.coreanimation.draw.PBGRAXm_A2Xhf`), then the poster's image layers (`Head.HEIC`,
  `Body.HEIC`, ~1100x1200) each followed by a 48-vertex shadow/mask draw (`...TmuaA2Xhf_Isrc_Isqr`). These first ~14
  draws cost **11.5 of 13.8 ms** (pages), **8.9 of 10.6** (warm open), **9.0 of 10.9** (CC) of the heavy pass, and are
  identical in order and pipelines frame to frame (`HM_DD` dump; vertex data not yet compared in full: the kernel log
  cuts the dump line).
- Every full-screen layer costs ~1.6-2 ms in sysmem on the A620 (`hmbench` W5-W7, the same on Turnip: a hardware
  floor). Forcing these passes into GMEM is slower (CA loads the 11 MB UBWC display surface: per-tile load + store;
  colour fills do not get cheaper in GMEM, W5). `HM_DEADFILL` fires, but not on these fills (it needs the same geometry
  drawn twice).

An Apple GPU (tile-based deferred, hidden-surface removal) pays almost nothing for opaque layers stacked under others,
and Android on this same phone composites the wallpaper on a display plane. HakiosMetal has neither, so it pays for the
whole stack on every heavy frame.

## Goal

Stop paying for what does not change or cannot be seen, inside the driver (CoreAnimation untouched, pixels identical):
heavy home-page frames under the 11.1 ms budget, and the same mechanism lowering CC and the warm app open.

## Steps

1. **Measure exactly what the stack is.** Extend `HM_DD` (or `HM_TRACE=2`) to print, per draw, a hash of the vertex
   bytes and constant bytes, the bounding box of its vertices in target pixels, the blend state, and each bound
   texture's content generation. Capture page swipes, CC, a warm open; with the motion parallax setting as shipped and
   with Reduce Motion on (the poster may move with device motion: the accelerometer reports to iOS, the gyroscope waits on LOC-03). Answer: does
   each of the 4 fills cover the whole target; is the first one opaque over everything; which draws of the prefix change
   between frames, and why.
2. **Hidden-draw removal** (`HM_OCCLUDE`, default off until verified). Generalise `HM_DEADFILL`: an opaque draw (no
   blending, all channels, no discard, no framebuffer read, no depth/stencil) whose rasterised area covers the pass's
   whole render area takes back every draw before it in the pass (sysmem; the recorded words since the pass start), and
   the pass's colour load becomes DontCare. Host tests on the fake GPU: same pixels with and without; refusals (blend,
   discard, partial cover, MRT, a draw that writes a buffer). Phone: pixel diff + v4 bench.
3. **Covered passes in GMEM** (`HM_GMEM_COVERED`, default off until verified; replaces the static-prefix cache, owner
   decision 2026-12-01). The poster wallpaper moves with device motion once the gyroscope reports (LOC-03), so a cache
   of unchanged draws would mostly miss, and CoreAnimation's dirty rectangles already skip what does not change. Make
   the redraw cheaper instead: a sysmem pass whose first surviving draw (after HM_CULL) is an opaque cover of its whole
   render area does not need its old pixels, so draw it in tiles (GMEM) with no load: the blended layers above blend
   on-chip and the target is stored once, instead of each layer's read-modify-write in DRAM. Host tests: same pixels
   as sysmem; refusals (no cover, partial cover, MRT the cover leaves, fetch before the cover). Phone: pixel check +
   v4 bench A/B. GPU-01 W5 (colour fills not cheaper in GMEM) says measure, not assume.
   *Parked:* `HM_PREFIX_CACHE` (static-prefix reuse) until LOC-03 makes parallax real; then measure per-draw changes
   with HM_PREFIX_DUMP (it may only pay with Reduce Motion on).
4. **Phone checks**: pixel-identical screenshots with each switch on and off (linear display `HM_UBWC_DISPLAY=0` for
   readable shots: CC, App Library, dock, home pages, Safari, Photos); v4 bench 3 interleaved runs per variant
   (`pa fpsbench`, `pa benchsum`): baseline vs +HM_GMEM_COVERED; profile heavy frames again
   (`tools/agent/prof/prof.sh`).
5. **The rest of GPU-01's open list moved to GPU-04** (slow colour fills, CC blur chain, app-open snapshot passes).
   Still here: the pool_v2 ceiling (862/920 MB, 27 refusals under Safari, GPU-01 Part 1) before pool_v2 is made the
   default.

## Done when

- Heavy home-page frames' GPU time p50 under 11.1 ms; v4 bench pages on-time >= 85% and GPU-bound share (`gpu>vs`)
  under 10%, with CC and warm open measurably better than the GPU-01 result (3 runs each, `pa benchsum`).
- Zero pixel differences against cache-off on the listed screens; host tests green on both chips.
- Smoke test passed (10 min, 0 panics, 0 new CRASH lines, display/touch/Wi-Fi/cellular), switches default on in the
  same merge, merged into main, `devices/redfin/device.conf` and docs updated.

## Stop and report if

- The prefix is not static between frames (parallax or animation moves it every frame): report what changes; DSP-01
  or a reduced-rate reuse (an owner decision: it shows stale pixels) are the alternatives.
- Any pixel difference that cannot be explained and removed, or a GPU fault.

## Result log
- 2026-12-01 19:18 mcp [rdsp01a (0944DF45)]: Step 1 complete (logs/gpu03-prefix-live.log, 200 backboardd passes): root-caused HM_CULL miss on dirty-rect fills D0..D3 (~6.6ms Home / ~5.9ms CC) to floor-1/ceil+1 rounding in cullNote; verified D4..D18 wallpaper stack (~6.4ms Home / ~4.1ms CC) is 100% static with zero motion parallax and zero texture writeGen changes. Branch task/GPU-03 at 28e18127, phone clean & released. Ready for Step 2 (HM_OCCLUDE) and Step 3 (HM_PREFIX_CACHE).
- 2026-12-01 20:13 GPU-03/claude [rdsp01a (0944DF45)]: HM_CULL rounding fix (ffac7d0e): cullNote's victim box now pixel-centre rule +-1/64 px instead of floor-1/ceil+1 (cover box likewise), so CA's opaque dirty-rect fills are culled under the wallpaper's scissored first fill. Prefix dump (logs/gpu03-prefix-fix.log): leading opaque fills provably covered 0/616 -> 438/468 (499 Mpx in 200 passes). v4 bench 3x interleaved (gpu03-base vs gpu03-cullfix, rdsp01b): pages on-time 66.7->75.3%, gpu>vs 38.2->22.0%; CC 54.7->76.0%, gpu>vs 67.0->25.5%, gpu p50 15.0->8.2 ms; open 73.5->80.6%; settings 96.5->97.3%. Host tests 402x2 green. Next: manifest + smoke + merge, then Step 3 (HM_PREFIX_CACHE for the static wallpaper stack D4..D18).
- 2026-12-01 20:26 GPU-03/claude [rdsp01a (0944DF45)]: merged: task/GPU-03 into main (6f7afb4c, merge 8cf1aacf): HakiosMetal ffac7d0edc (HM_CULL pixel-centre rounding) is the manifest default. Smoke 10.5 min on rdsp01b (fpsbench gpu03-smoke + 15 swipe rounds + sleep/wake): panic 0, CRASH 0 new, metal all on hm, Wi-Fi (nettest HTTPS 200 via en0) and cellular (CommCenter up, datacap/data_fwd/ack 1) fine; state diff: HakiosMetal bundle no drift. Installed with pa put (bin + CodeResources), not state apply: main's manifest still names INT-01's kernel and would reset kern.sweet_qmi_vocoder/voice_proxy that rdsp01b runs. Task stays doing: Step 3 (HM_PREFIX_CACHE for the static wallpaper stack D4..D18, ~4-6 ms of heavy frames) is next; Step 2 (HM_OCCLUDE) mostly subsumed by HM_CULL=2 now (sysmem passes load nothing).
- 2026-12-01 21:30 GPU-03/claude [rdsp01a (0944DF45)]: Step 3 HM_GMEM_COVERED (46f411aa, branch only, default off): REJECTED by the v4 bench. Pixels identical to sysmem (linear display shots home/CC/App Library: only the clock differs), covered passes do go to tiles (0.2-1.9 per buffer, ~38 tiles each), but gpu03-cov0 vs gpu03-cov1 (+HM_GMEM_UBWC=1), 3 interleaved runs each on rdsp01b: pages on-time 72.9 -> 53.6%, settings 97.1 -> 62.4% (gpu p50 4.4 -> 15.4 ms), cc 77.4 -> 66.3%, open 82.0 -> 76.8%. Why: hmbench W7 (4 draws) gains in tiles (1.7 -> 0.6 ms a layer), but CA's covered passes have ~40 draws (Settings: a white cover + many text draws) and GMEM replays every draw in each of ~38 tiles; the command processor's per-draw cost (~12 us) times draws x tiles outweighs the bandwidth saved. Also found: hmbench W5/W6 untextured colour fills ~2.2 ms a full-screen layer in sysmem AND in tiles (shader/raster bound, not memory). Phone back to manifest, state diff no drift. Open: why vertex-colour fills are 3-4x slower than textured layers in tiles (fs codegen/output precision?); CC blur chain; app-open snapshot passes; prefix cache parked until LOC-03.
- 2026-12-06 03:14 GPU-16/antigravity [rgpu16b (E9E0708E)]: Owner policy decision: close GPU-03 without HM_PREFIX_CACHE (HM_CULL pixel-centre rounding merged in 6f7afb4c, home/settings already 97-99% on-time at 5.3 ms/frame after GPU-05..14, and LOC-03 parallax invalidates static wallpaper prefixes).
