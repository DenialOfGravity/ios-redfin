# GPU-15: Owner decision on `GPU-03` `HM_PREFIX_CACHE` policy & residual `Measure` depth-clear store action

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/GPU-15` (not yet created) |
| Priority | tier 4 of 4 |
| Value / complexity | 2/5 / 2/5 |
| Phone use | light |
| Owner needed | yes (decision on `GPU-03` `HM_PREFIX_CACHE` stale-pixel / parallax policy) |
| Depends on | GPU-14 |
| Related | GPU-03, GPU-14, LOC-03 |
| Kernel changes | none |

## Open Owner Decision & Small Follow-up

1. **Owner decision — `GPU-03` `HM_PREFIX_CACHE` (static wallpaper-stack prefix reuse) vs closing `GPU-03`**:
   - `GPU-03`'s `HM_CULL` fix is merged, `HM_GMEM_COVERED` was A/B-rejected, `pool_v2` + `PoolPurgeHook` + `HM_MEMLESS_LAZY` are active, and `GPU-05`/`10`/`11`/`12`/`13`/`14` already hit `pages` `p95 33.3 ms`, `gpu>vs 7.9%`, `settings 98.9%`, `GPU ms/frame 5.3 ms`.
   - **Question for owner**: Should we implement `HM_PREFIX_CACHE` (caching the static wallpaper stack D4..D18 to save ~4–6 ms on heavy home/CC frames, with a possible stale-pixel trade-off once `LOC-03` parallax or animated wallpapers are active), or close `GPU-03` as superseded?
2. **Small residual app polish — `Measure` depth-only clear `storeAction == 2` (`MTLStoreActionMultisampleResolve`)**:
   - After GPU-14 eliminated all `Measure` unbound-buffer and `supportsSampleCount:` refusals, 9 lines remain in `Measure.log`:
     `refused: a pass that only clears: depth store action 2: DontCare (0) and Store (1) are served`.
   - Under `HM_MSAA_FALLBACK` (where 4x MSAA depth is downgraded to 1x), a clear-only pass with `depthAttachment.storeAction == MTLStoreActionMultisampleResolve (2)` can either downgrade to `DontCare`/`Store` when the depth texture is 1x or resolve-store cleanly.

## Done when

- Owner decision recorded on `GPU-03` (`HM_PREFIX_CACHE` implemented or `GPU-03` closed).
- Optional: `Measure` depth-clear `storeAction=2` handled with host unit test + live `Measure.log` 0 refusals.

## Result log
- 2026-12-06 03:14 GPU-16/antigravity [rgpu16b (E9E0708E)]: Owner policy decision: close GPU-03 and GPU-15 without HM_PREFIX_CACHE; residual Measure clear-only depth storeAction=2 polish folded into GPU-16.
