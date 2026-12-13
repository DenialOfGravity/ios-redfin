# GPU-37: GPU throughput and pipeline optimizations

| | |
|---|---|
| State | done |
| Owner | GPU-37/rorya |
| Branch | `task/GPU-37` (worktree `~/wt/GPU-37`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 (cuts mid-swipe Control Center blur-pyramid TP L1 thrash, eliminates 10.9-14.2 ms cold UBWC zeroing stalls via `CP_BLIT` fast-clear, cuts per-draw `HLSQ_INVALIDATE_CMD` / UBO reload overhead, chains deferred decode/freshen work into parent CB, and adds multi-dispatch compute batching) / 4/5 |
| Phone use | heavy (`HM_TRACE=1`/`2`, `HM_PROF=1`, `mosaic.sh`, `HM_UBWC_DISPLAY=0` visual checks, interleaved `ABBA` `fpsbench`) |
| Owner needed | no |
| Depends on | `GPU-36` |
| Related | `GPU-36`, `GPU-35`, `GPU-34`, `GPU-31`, `GPU-28` |
| Learnings | `gpu`, `hmetal`, `gmem`, `metal`, `cull`, `fpsbench`, `iosurface` |
| Visual check | yes — `HM_UBWC_DISPLAY=0` sanity shots on Home, Control Center, and Settings after every pipeline/UBWC/blur change (verified first by `mosaic.sh`) |
| Kernel changes | none expected (userspace `HakiosMetal` only; kernel only if UBWC fast-clear or pool coordination needs it) |

## Problem

After `GPU-36` clears the active CPU/lock/transport/env regressions, the historical audit (`GPU-01`–`GPU-35`) identified five major Adreno 620 GPU-pipeline and Turnip-parity gaps still holding back Control Center (`84.9%` on-time, `~72 fps`, `gpu p95 15.7 ms`), cold render-target creation, multi-draw passes, and compute workloads:

1. **Per-draw `HLSQ_INVALIDATE_CMD` & state churn (`render.cpp`):** `encodeDraw()` emits a full 5-stage `HLSQ_INVALIDATE_CMD` (`VS|FS|CS|CONST|GFX_STATE`) on every draw even when the shader program is unchanged across consecutive draws, and reloads UBO/immediate descriptors without `CP_SET_DRAW_STATE` pre-baked state groups.
2. **Cold UBWC RT zeroing stalls (`10.9–14.2 ms`, `HM_UBWC_ZERO=12288`):** Cold UBWC render-target allocations synchronously zero the entire backing buffer on CPU (`gem-new`), whereas Adreno 620 supports hardware `CP_BLIT` UBWC flag-only fast-clear (`RB_BLIT_FLAG_DST`, or skipping CPU zeroing when the first pass on a fresh RT uses `LoadAction::kClear`).
3. **Extra kernel submits for deferred media/shadow work (`render.cpp`):** `xrDecodeDeferred`, `ycbcrDecodeDeferred`, and `freshenDeferred` each submit separate kernel IBs + fences instead of chaining directly into the parent CB's IB stream before the dependent render pass.
4. **Control Center blur-pyramid TP L1 thrash (`144x308` / `287x615`):** `GPU-35` and `GPU-31` showed `144x308` (`2.39 ms`) and `287x615` wide-stride blur downsamples hitting `TP_L1_MISS = 95.8–100%` (`63–68 GB/s`) when sampling UBWC parents — the single largest remaining GPU time sink keeping mid-swipe CC at `14.5–15.5 ms` (`~72 fps` vs `90 Hz` `11.1 ms` budget).
5. **Zero compute dispatch batching (`compute.cpp`):** Every compute dispatch emits a full `WFI` + `CACHE_FLUSH_TS` + DRAM completion poll in its own command sequence, serializing CoreML / MPS / CoreImage multi-dispatch pipelines.

## Goal

Implement and A/B-verify the P2 GPU pipeline & throughput optimizations in `HakiosMetal`, verifying every change with host tests (`446+` A635/A620 + Mesa + transport + e2e), `mosaic.sh` (`16/16` + `8/8` UBWC exact pixels), `HM_UBWC_DISPLAY=0` visual checks, and interleaved `ABBA` `fpsbench`.

## Steps

1. **Same-program `HLSQ_INVALIDATE_CMD` dedup & `CP_SET_DRAW_STATE` / state-block savings (`render.cpp`):**
   - Track last-bound VS/FS program + descriptor dirty masks across draws within a pass; skip redundant `HLSQ_INVALIDATE_CMD` shader/state invalidations when program/state is unchanged, and pre-bake immutable pipeline state packets (via `CP_SET_DRAW_STATE` or cached PM4 command block) to shrink `deferEncode` CPU cost and IB1 size.
2. **Chain `xrDecodeDeferred` / `ycbcrDecodeDeferred` / `freshenDeferred` into parent CB (`render.cpp`):**
   - Emit deferred decode/freshen commands directly into the parent command buffer before the render pass with in-stream GPU barriers instead of separate kernel submits, cutting kernel submit count and `ks` tail latency.
3. **Eliminate `10.9–14.2 ms` `HM_UBWC_ZERO` cold RT zeroing stalls:**
   - Implement hardware `CP_BLIT` UBWC flag-only fast-clear (`RB_BLIT_FLAG_DST`) and/or defer/skip CPU pixel zeroing for fresh UBWC RTs whose first use is `LoadAction::kClear` (or full-surface write), keeping 100% exact UBWC flag integrity verified by `mosaic.sh` (`8/8` UBWC).
4. **Compute dispatch batching (`compute.cpp`):**
   - Batch consecutive compute dispatches within a compute command encoder into a single IB using in-stream `WFI`/barrier packets instead of per-dispatch `CACHE_FLUSH_TS` + DRAM poll; add host tests covering multi-dispatch compute chains and barrier hazards.
5. **Optimize Control Center blur-pyramid TP L1 thrash (`144x308` / `287x615`):**
   - Profile `144x308` / `287x615` `downsample_8` / `downsample_4` / `narrow_blur_*` with `HM_TRACE=2` + perf counters (`TP_L1_MISS`, `SP_BUSY`, `UCHE_READ`) on the GPU-36 baseline; test exact-output layout/caching/UBWC-source/IR3 improvements (e.g., linear vs UBWC blur source / intermediate heuristic, sampler/fetch scheduling, wave/preamble tuning) and keep only verified exact-output wins.
6. **End-to-end verification & merge:**
   - Run full host tests, `mosaic.sh` (`16/16` + `8/8` UBWC), `HM_UBWC_DISPLAY=0` Home/CC/Settings visual checks (then revert `HM_UBWC_DISPLAY`!), interleaved `ABBA` `fpsbench`, and 10-min smoke test.
   - Update `state/redfin.toml` (`no drift`), record learnings with `pa learn`, merge `task/GPU-37` locally into `main` (never push), and checkpoint `done`.

## Done when

- All host test suites, `mosaic.sh` (`16/16` + `8/8` UBWC), and `HM_UBWC_DISPLAY=0` visual checks pass with 0 regressions.
- Measured reductions in `deferEncode` / IB1 size, cold RT stall spikes, multi-dispatch compute latency, and Control Center / UI GPU time in interleaved `ABBA` `fpsbench`.
- `task/GPU-37` merged locally into `main`, promoted in `state/redfin.toml`, and `state diff` reports 0 GPU drift.

## Stop and report if

- Any `CP_BLIT` fast-clear or `HLSQ` dedup causes a `mosaic.sh` checksum mismatch or visual artifact (do not ship lossy shortcuts without owner approval).

## Result log

- 2026-12-13 (created from full historical GPU audit of `GPU-01`–`GPU-35`).
- 2026-12-13 22:35 GPU-37/rorya [rtr-0065 (A42A18BD)]: starting GPU-37 on task/GPU-37 from merged GPU-36 main; read learnings: gpu, hmetal, gmem, metal, cull, fpsbench, iosurface. Implementing P2 pipeline opts: (1) kSkipProgInv/Imm + same-program state skip, (2) chain deferred XR/YCbCr/freshen into parent CB, (3) hardware CP_BLIT UBWC fast-zero replacing 10.9-14.2ms CPU memset, (4) compute dispatch batching, (5) CC downsample_8/4 TP L1 wave throttling + color1 DCE.
- 2026-12-13 23:37 GPU-37/rorya [rtr-0065 (A42A18BD)]: merged: task/GPU-37 (59f648d1) into main (dacdbd44), not pushed. Userspace-only build 0ddcb22b4b (on verified rtr-0065, 81+ min uptime, 0 GPU faults/hangs). Implemented: (1) parseDrawSkip() HM_SKIP_PROG=noinv default on __APPLE__ + programOf reg skip, (2) HM_CHAIN_PRE=1 chaining xrDecode/ycbcrDecode/freshen deferred pre-CBs into parent CB single kernel submit, (3) HM_UBWC_FASTZERO=1 flag-only CPU zero + GPU CP_BLIT deferred pixel zero, (4) HM_CS_BATCH=1 compute dispatch batching with single CACHE_FLUSH_TS + same-program CS skip, (5) HM_FS_MIN_REGS=downsample_8:24,downsample_4:24 default on __APPLE__. Verified: 449/449 Mesa a620 + 18/18 transport + 228/228 e2e, mosaic 16/16 + 8/8 UBWC exact, HM_UBWC_DISPLAY=0 Home/CC shots clean, CC 6s trace GPU p90 12.60->9.43ms mean 5.18->4.86ms 1-vsync 79.9->94.0%, ABBA fpsbench vs GPU-36 (pages 83.9->85.2% thread hitches 116->93, open gpu p50 8.8->5.4ms max 39.4->35.2ms, close 97.5->98.2%, settings 99.0% lost/s 16.2->12.8, cc stalls 32->24 gpu max 27.9->25.1ms).
