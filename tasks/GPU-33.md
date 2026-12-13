# GPU-33: Cross-encoder sysmem pass planner & clear DCE: non-adjacent pass hoisting, memoryless clear scissoring, and oversized-RT clear bounding

| | |
|---|---|
| State | done |
| Owner | GPU-33/gemini |
| Branch | `task/GPU-33` (worktree `~/wt/GPU-33`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (collapses 71.9% of Control Center 1125x2436 pass splits and eliminates 0.43-1.9 ms/frame of redundant sysmem clears) / 4/5 |
| Phone use | medium (`mosaic.sh`, `HM_UBWC_DISPLAY=0` `abshots.sh` visual gate, `HM_PERF`/`HM_TRACE=2` short CC trace, `replay-bench.py` / `fpsbench` A/Bs) |
| Owner needed | no (optional final visual glance at Control Center sliders, widgets, and home bar) |
| Depends on | nothing (builds on `GPU-30` `HM_UBWC_RT=1` and `GPU-31` `sweettrace` v2) |
| Related | **GPU-31 (do not duplicate Part 1 `HM_FS_WAVE64` or Part 3 `HM_DEFER` CPU/early-submit work)**, GPU-03 (`HM_CULL`), GPU-04 (`HM_PREFIX_DUMP`), GPU-05 (`HM_UBWC_MEMLESS`), GPU-28, GPU-29, GPU-30 |
| Learnings | `gpu`, `gmem`, `hmetal` |
| Visual check | yes (Control Center sliders/modules, home bar, widgets, folders, Spotlight with `HM_UBWC_DISPLAY=0`) |
| Kernel changes | none (`phone/hmetal/upstream/` core + host tests, `state/redfin.toml` if an `HM_*` default changes) |

## Problem

Host audit of `GPU-28` (`11,930` CBs), `GPU-31` (`gpu31-blur/trace.swtr`, `w64-a.hmt`, `cc1.hmt`), `GPU-05`
(`backboardd-10315-7.hmt`, `HM_TRACE_DRAW_TS=1`), and `GPU-04` (`prefix-all.log`, `prefix-open.log`) decoded
CoreAnimation's two `HM_ENC` FNV-1a label hashes (`#c3bbaf24` = `com.apple.coreanimation.assembly-encoder`,
`#5624f77f` = `com.apple.coreanimation.offscreen-encoder`) and identified three TBDR-assumption overheads in
`backboardd` sysmem composition that current adjacent-only `HM_PASS_MERGE=1` and intra-pass `HM_CULL=2` miss:

1. **Non-adjacent `1125x2436` splits from independent `#c3bbaf24` (`com.apple.coreanimation.assembly-encoder`) offscreen
   passes:** In `gpu31-blur` (`605` CBs, `510` split CBs, `1,190` `1125x2436` splits), **`71.9%` (`856 / 1,190`) of
   splits** (`51.4%` in slipped `>11.11 ms` CBs; `1,102` splits in `GPU-28`) are `207x459` / `207x460` `clear/store`
   slider-module assemblies (`P3`, `P5` in `w64-a.hmt` `CB 1311`) that run only `fixed_frag_lph_cph` +
   `attachment_clear_frag_lph`, read **zero** `1125x2436` pixels, and write distinct BOs, yet split `1125x2436` into 3
   passes (`P2, P4, P6`), forcing two mid-frame `WFI` + `PC_CCU_FLUSH_COLOR_TS` + `CACHE_INVALIDATE` barriers and
   closing `HM_CULL=2`'s cull window early. Across `GPU-28` (`22,767` splits), another `72.4%` (`16,493`) of splits are
   sub-rect backdrop chains (`<=450x160` strips/home-bar `47.7%`, widget/module backdrops `24.7%`) that whole-texture
   hazard tracking treats as full-screen RAW barriers even when sibling rects are disjoint.
2. **Unscissored full-screen `color1` (`memoryless` `a1`) `attachment_clear_frag_lph` draws (`430.8 us`/frame):** CA
   emits `0,0,1125,2436` (`2.74 MP`) `attachment_clear_frag_lph` quads on `color1` (`w=0x2`, `color0 mask=0x0`) before
   writing and `fbRead`ing small (`60x36`..`96x96`) clip/mask rects (`prefix-open.log` PASS 2 `D 6..11`). In A620
   sysmem (`backboardd-10315-7.hmt`), one unscissored `P2` clear costs `430.8 us` vs `1.7-2.5 us` when scissored (`P10`).
3. **Full-target `LoadAction::kClear` on oversized pooled offscreen RTs (`845-996 us`/hit):** When a recycled
   `1131x2442` RT backs a `72x24` (`narrow_blur_23`) or `56x97` (`downsample_4`) `clear/store` pass (`CB 2369` `P16`,
   `CB 2715` `P5`/`P16`), sysmem `encodeBegin` clears all `2.76 MP` (`845-996 us` vs `14-30 us` on right-sized RTs).

*(Ruled out by host audit — do not implement: unread `color1` MRT1 store masking had `0 / 1,193` hits in `prefix-*.log`;
out-of-process / post-commit whole-CB holdback worsens `HM_DEFER` `ks` latency; 2D blitter engine routing lost in `GPU-04`.)*

## Goal

Reduce `backboardd` sysmem pass splits, mid-frame CCU flushes, and wasted clear bandwidth without adding post-`-commit`
CPU latency or changing a single rendered pixel.

## Steps

### Part 1: Whole-texture encoder hoisting (`HM_PASS_HOIST=1`)
1. Record per-pass resource summaries (`written` target BOs/ranges, `read` texture/buffer BOs/ranges) as passes encode
   into per-pass PM4 chunks (or pre-commit `Deferrer` pass nodes) with zero extra draw-level replay after `-commit`.
2. When offscreen pass `P_off` sits after an open/previous sysmem pass `P_main` (`1125x2436`) and has **no RAW/WAW/WAR
   hazard** against `P_main` (`reads(P_off) ∩ writes(P_main) = ∅`, `writes(P_off) ∩ (reads(P_main) ∪ writes(P_main)) = ∅`),
   hoist `P_off` ahead of `P_main` and fuse `P_main` with the following `1125x2436` pass (preserving `HM_CULL=2` across
   the merged pass and emitting one barrier before the first draw in `P_main` that samples `P_off`).
3. Add deterministic host unit + e2e tests (`CHIP=a620`) covering independent offscreen hoisting, true RAW backdrop
   blocking (must NOT hoist), WAW same-BO blocking, and cross-hoist `HM_CULL=2` correctness.

### Part 2: `sysmem` `color1` `attachment_clear` scissor shrinking & oversized-RT clear bounding (`HM_CLEAR_DCE=1`)
4. In `CommandBuffer` sysmem pass resolution (`render.cpp`, alongside `cullResolve()`), track draws writing only
   `DontCare` memoryless `color1` (`attachment_clear_frag_lph`, `w == 0x2`): compute the bounding union of subsequent
   `color1` writes/`fbRead`s up to the next full `color1` clear or pass end, and patch the clear draw's scissor word
   in-place (or `CP_NOP` it if no `fbRead` follows). Verify host tests (`CHIP=a620`).
5. Audit why `1131x2442` backs `72x24` / `56x97` passes (`CA` pool vs `HM_RT_CACHE_SLACK=100`): if `HM_RT_CACHE_SLACK`,
   cap linear/UBWC dimension blowup; if `CA`'s own texture pool, check whether `LoadAction::kClear` on a CB-local
   offscreen texture whose later CB samplers stay within the drawn bbox (plus filter margin) can scissor the sysmem
   clear safely. Only implement if provably pixel-exact.

### Part 3: Sub-rect (`R_read` / `R_write`) sibling backdrop hoisting feasibility & A/B validation
6. Measure on a fresh `HM_TRACE=2` + texture-ID dump of home/widgets/CC whether sibling sub-rect backdrop chains
   (`64x64`, `269x107`, `448x64`, `284x611`) have cleanly extractable UV `R_read` rects disjoint from prior sibling
   `R_write` rects (`R_write(A) ∩ R_read(B) = ∅`). Prototype behind `HM_PASS_HOIST=2` only if the GPU win exceeds CPU
   bookkeeping cost.
7. Gate all enabled switches with `mosaic.sh` (`16/16` exact), `HM_UBWC_DISPLAY=0` visual diff (`abshots.sh` on CC,
   sliders, home bar, folders, widgets), short `HM_PERF` CC trace (confirming `1125x2436` pass count `3 -> 1` on steady
   CC frames and `P2` `attachment_clear` `430 -> <10 us`), and `3x` interleaved `replay-bench.py` / `fpsbench` A/Bs
   (with `HM_UBWC_DISPLAY=1` restored).

## Done when

- Host tests (`CHIP=a620`) and `mosaic.sh` (`16/16` exact) pass; visual check (`HM_UBWC_DISPLAY=0`, then reverted)
  shows zero artefacts across Control Center, sliders, home bar, widgets, and folders.
- Each part (`HM_PASS_HOIST=1`, `HM_CLEAR_DCE=1`, and `HM_PASS_HOIST=2` if built) has clean A/B numbers; winners
  default ON in `state/redfin.toml` and `phone/hmetal` with `state diff` showing no new drift; losers recorded with
  numbers and left off.

## Stop and report if

- Any pass hoist or scissor-shrunk clear produces a pixel mismatch in `mosaic.sh` or live CA materials.
- Reordering increases `commit -> kernel submit` (`ks`) CPU time enough to offset the GPU savings.
- Fixing oversized `1131x2442` clears would require guessing CA shader UV bounds without proof.

## Result log
- 2026-12-12 20:17 GPU-33/gemini [rtr-0062 (FEDA2604)]: starting: worktree ~/wt/GPU-33 created; auditing CommandBuffer/Deferrer/cullResolve/RT-cache for Part 1 (HM_PASS_HOIST=1) and Part 2 (HM_CLEAR_DCE=1 + oversized-RT clear audit). Learnings read: gpu L27-L30, gmem L1-L4, hmetal L1-L5, cull L1.
- 2026-12-12 23:20 GPU-33/gemini [rtr-0062 (FEDA2604)]: handover to antigravity: committed task/GPU-33 (5efd3501) in ~/wt/GPU-33 implementing Part 1 HM_PASS_HOIST=1 (in-place std::rotate whole-texture offscreen hoisting + late-hazard abortHoist + tracePass stamp fix) and Part 2 HM_CLEAR_DCE=1 (path_blit_vert_lph geometry decode + backward memoryless color1..N scissor-shrink/CP_NOP in cullResolve + unread initial LoadAction::kClear CP_NOP); syntax-verified -Wall -Wextra -Werror; Part 2 Step 5 oversized 1131x2442 clears traced to CA's own pool (not HM_RT_CACHE_SLACK). Phone untouched (0 overlays/temp overrides). Next for antigravity: add GPU-33 unit/e2e tests in render_test.cpp, run CHIP=a620 host suite (note build.sh L36-40 fixture touch before MESA=1 make test), build hmetal-mesa task/GPU-33, run mosaic.sh + HM_UBWC_DISPLAY=0 abshots + HM_PERF CC trace + 3x replay-bench/fpsbench A/Bs, promote winning defaults.
- 2026-12-12 23:45 GPU-33/antigravity [rtr-0062 (FEDA2604)]: A620 host tests green (441/441 upstream + 5/5 GPU-33 + 18/18 transport + 226/226 e2e) on task/GPU-33 (2027a6b7); read learnings gpu L25-30, gmem L1-4, hmetal L1-5, cull L1, fpsbench L1-2. Building hmetal-mesa task/GPU-33 next.
- 2026-12-13 01:12 GPU-33/antigravity [rtr-0062 (FEDA2604)]: merged: task/GPU-33 (4a41eb88) into main (ff0c7663), not pushed. Promoted HakiosMetal.bundle cd788eb04c with HM_CLEAR_DCE=1 default ON and HM_PASS_HOIST=0 opt-in; A620 host 441/441 + transport 18/18 + e2e 226/226; mosaic 16/16 exact ([], HM_CLEAR_DCE=0, HM_PASS_HOIST=1); visual A/B (HM_UBWC_DISPLAY=0, reverted) clean across Home/CC/Spotlight/AppLib; 3x interleaved fpsbench A/B (rtr-0062, HM_UBWC_DISPLAY=1): open 74.9->78.1% (+3.2 pts, gpu>vs 39.5->35.4%, gpu p95 24.1->22.0 ms), settings 96.9->97.9% (hitches 24->12, stalls 11->6), close2 95.4->95.8%, open2 hitches 9->6. HM_PASS_HOIST=1 left opt-in (CA 207x459/460 CC slider passes sample 1125x2436 backdrop on later fixed_vert_lph_spc draw -> hoist-abort-late; no fpsbench gain); Part 2 Step 5 (1131x2442 oversized RTs come from CA pool, not HM_RT_CACHE_SLACK) and Part 3 Step 6 (sysmem sub-rect hoist no-go) audited and closed. Overlay promoted; HakiosMetal.bundle hash drift 0 on main.
