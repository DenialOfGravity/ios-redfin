# GPU-14: Follow-up GPU items & owner decisions (GPU-03 HM_PREFIX_CACHE policy, Spotify uint fb-fetch, optional unbound buffers, W5/W8 wave size)

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/GPU-14` (not yet created) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 / 3/5 |
| Phone use | light–medium |
| Owner needed | yes (decision on `GPU-03` `HM_PREFIX_CACHE` stale-pixel / parallax policy) |
| Depends on | GPU-13 |
| Related | GPU-03, GPU-04, GPU-05, GPU-13, LOC-03 |
| Kernel changes | none |

## Open Owner Decisions & Remaining GPU Candidates

Items parked from `GPU-03` / `GPU-04` / `GPU-05` and per-app log sweeps during `GPU-13` that either require an owner trade-off decision or deeper app-specific shader inspection:

1. **Owner decision — `GPU-03` `HM_PREFIX_CACHE` (static wallpaper-stack prefix reuse) vs closing `GPU-03`**:
   - `GPU-03`'s `HM_CULL` fix is merged, `HM_GMEM_COVERED` was A/B-rejected, and `pool_v2` (`kern.sweet_gpu_pool_fit=1`, `kern.sweet_gpu_pool_drainall=1`, `PoolPurgeHook`, `HM_MEMLESS_LAZY`) is active.
   - `GPU-03` now meets or exceeds most targets after `GPU-05`/`10`/`11`/`12`/`13` (`pages` `p95 33.3 ms`, `gpu>vs 7.9%`, `open 90.6%`, `open2 73.0%`, `settings 98.9%`).
   - **Question for owner**: Should we implement `HM_PREFIX_CACHE` (caches static wallpaper stack D4..D18 to save ~4–6 ms on heavy frames, with a possible stale-pixel trade-off once `LOC-03` parallax or animated wallpapers are active), or close `GPU-03` as superseded?
2. **`Spotify` `air.render_target` input of type `uint` (`256` refused pipelines in `Spotify.log`)**:
   - `Spotify` (`EC + HB` on `BGRA8Unorm` `80` and `RGBA8Unorm` `70`) fails `air_to_nir.c:2509`: `interface: an air.render_target input of type uint`.
   - Adreno's `txf_ms_fb` returns normalized `float4` (`0..1`) rather than raw packed `uint32`. Inspect `Spotify`'s `EC + HB` AIR bitcode on-device to verify exact channel packing (BGRA vs RGBA unorm4x8) before implementing `uint` framebuffer fetch in `air_to_nir.c`.
3. **Optional/dead unbound buffer slots (`Measure` / `SceneKit` & `mediaanalysisd-service` / CoreML)**:
   - `Measure.log` (`38` refusals): `commonprofile_vert: no buffer bound at index 1 (its constant buffer)`.
   - `mediaanalysisd-service.log` (`80` refusals): `cnnConvArray_8xIn_8xOut_1_1: no buffer bound at index 4`.
   - Investigate whether statically unreachable / dynamically guarded buffer slots in AIR/NIR can safely bind a zero-filled dummy buffer instead of failing the draw/dispatch.
4. **Exploratory — `GPU-04`/`GPU-05` plain colour-only shader (`W5`/`W8`) `THREAD64` vs `THREAD128` on A620**:
   - Host `ir3_compiler` disassembly (`GPU-13`) shows `tri_color_fs` (`W5`, 5 instrs) and `tri_cflat_fs` (`W8`, 5 instrs) have zero texture ops, where `ir3_should_double_threadsize` selects `THREAD64` while `tri_tex_fs` (`W10`) / `tri_texb_fs` (`W12`) get `THREAD128`. A/B whether forcing `THREAD128` for pure-ALU fragment shaders speeds up `W5`/`W8` and CoreAnimation gradient/fill draws.

## Done when

- Owner decision recorded on `GPU-03` (`HM_PREFIX_CACHE` implemented or `GPU-03` closed).
- At least items #2–#4 triaged with host tests + on-device A/B for any promoted change.
