# GPU-08: Research & design: Metal Apple4+ / GMEM framebuffer fetch and XR10 10-bit support in HakiosMetal

| | |
|---|---|
| State | done |
| Owner | antigravity |
| Branch | `task/GPU-08` (worktree `~/wt/GPU-08`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (faster CoreImage/MPS/Metal apps via GMEM programmable blending + optional true 10-bit P3/XR10) / 4/5 |
| Phone use | none for Phase 1 (research & audit); heavy for Phase 2 (HakiosMetal + hmbench + v4 bench + visual diffs) |
| Owner needed | no (optional visual check if 10-bit P3/XR10 is enabled) |
| Depends on | GPU-06 (baseline `HakiosMetal` `fc166227a3`) |
| Related | GPU-01, GPU-03, GPU-05, GPU-06, DSP-01 |
| Kernel changes | none for Metal GPU-family features; optional `SweetFramebuffer` 10-bit scanout changes in `xnu/src` only if Phase 2 enables XR10 end-to-end |

## Problem

`HakiosMetal` currently restricts advertised Metal capabilities so iOS frameworks and apps fall back to conservative paths:
1. **`HM_XR10=0` (default)**: `-[HakiosMetalDevice supportsExtendedXR10Formats]` returns `NO` and formats `550`/`551` (`RGB10A8_2P_XR10` / `_sRGB`) are downgraded to `BGRA8Unorm(_sRGB)` (except the narrow `HM_CA_B3A8` two-plane path for QuartzCore's `'b3a8'` surfaces). As a result, wide-color Display P3 / extended-range 10-bit surfaces fall back to 8-bit `BGRA8`.
2. **Conservative Apple GPU family / feature exposure**: `HakiosMetal` answers conservatively for higher Apple GPU families (`MTLGPUFamilyApple4+`) and Apple-specific tile-based features (programmable blending / framebuffer fetch, tile shaders, imageblocks, non-uniform threadgroups, argument buffer tier 2). Frameworks like `CoreImage`, `MetalPerformanceShaders` (`MPS` / `CoreML` GPU backend), and modern Metal apps fall back to multi-pass render targets or CPU paths instead of exploiting Adreno 620's native tile memory (GMEM).

Meanwhile, Pixel 5 hardware can natively do more than we currently expose:
- **Adreno 620** is a tile-based GPU with 512 KB–1 MB GMEM, native `A2B10G10R10` / 10-bit render targets, and hardware framebuffer-fetch / subpass blending inside GMEM.
- The **S6E3HC2** OLED panel and SM7250 MDP display pipeline support 10-bit colour paths.

## Goal

Audit which downgraded Metal capabilities actually hold back real iOS workloads (`CoreAnimation`, `CoreImage`, `MPS`/`CoreML`, `Photos`, games/apps), determine which ones map cleanly to Adreno 620 hardware in `HakiosMetal` without hurting frame pacing or memory bandwidth, and produce a **Phase 1 Go/No-Go design** before implementing any feature promotions.

## Steps

### Phase 1 — Research & Feature Audit (desk work, no phone needed)

1. **Catalogue every capability query and fallback in `HakiosMetal`**:
   - Inspect `phone/hmetal/upstream/plugin/HakiosMetal.m`, `phone/hmetal/bench/plugin.py`, and existing device logs (`asked and not implemented`, `HM_XR10`, `HM_CA_B3A8`, `supportsFamily:`, `supportsFeatureSet:`).
   - Check in the iOS 16.7 dyld shared cache (`QuartzCore`, `CoreImage`, `MetalPerformanceShaders`, `Photos`) what concrete shader/pipeline paths unlock at `MTLGPUFamilyApple3` vs `Apple4` vs `Apple5`, and what `supportsExtendedXR10Formats = YES` changes in `backboardd` / `SpringBoard`.
2. **Map candidate features to Adreno 620 hardware (`ir3` / GMEM / `a6xx`)**:
   - **Framebuffer fetch / programmable blending (`color(n)` fragment inputs)**: check how `HakiosMetal`'s AIR→NIR→IR3 compiler currently lowers framebuffer fetch and whether keeping those passes in GMEM eliminates render-target round-trips in `CoreImage` / `QuartzCore` blurs.
   - **Non-uniform threadgroups & subgroup/SIMD-group ops** (`MPS` / `CoreML` compute kernels).
   - **10-bit `XR10` (`550`/`551` and `BGR10_XR` `554`/`555`)**: check AIR encoding/decoding overhead, `SweetSurface` / `SweetFramebuffer` 10-bit scanout requirements, and **bandwidth impact** (10-bit surfaces increase memory traffic vs 8-bit `BGRA8` + UBWC, which directly affects `GPU-01`/`GPU-05` frame budgets).
   - **Tile shaders / imageblocks / argument buffers**: assess compiler + hardware gap vs actual caller demand on iOS 16.7 (iPhone X / A11 = `Apple4`).
3. **Write the Phase 1 design & Go/No-Go report**:
   - Rank each feature by: (a) real iOS workloads unlocked, (b) expected latency/bandwidth impact (positive or negative), (c) compiler/driver complexity in `phone/hmetal`.
   - Explicitly flag any feature that risks regressing `v4` bench (`pages`, `cc`, `close`, `settings`) or `GPU-05` UBWC wins.

### Phase 2 — Incremental Prototype & Verification (gated on Phase 1 Go)

4. Implement only the top-ranked positive-ROI feature(s) in `phone/hmetal` behind `HM_*` A/B switches (default off until verified).
5. Run the full host test suite (`a635` + `a620` unit, transport, e2e), targeted `hmbench` microbenchmarks (`CoreImage` blur, `MPS` gemm/conv, 10-bit render), `v4` bench (`pa benchsum`), and visual/smoke checks (`smoke.sh`).

## Done when

- **Phase 1 complete**: Capability audit + Adreno 620 mapping + ranked Go/No-Go report committed to `tasks/GPU-08.md`.
- **Phase 2 complete** *(if approved)*: Approved feature(s) merged with host tests passing, measurable gain (or verified P3 quality win within frame budget), and zero `v4` bench or visual regressions.

## Stop and report if

- Phase 1 finishes — **stop at the Go/No-Go gate** before editing `phone/hmetal` or `xnu/src`.
- Enabling `XR10` globally forces `backboardd` into wider uncompressed surfaces that blow the 90 Hz frame budget (`11.1 ms`) — recommend keeping `XR10` opt-in or scoped rather than global.

## Result log

### Phase 1 Capability Audit & Go/No-Go Report (2026-12-04, antigravity)

> **Verdict: SELECTIVE-GO for Rank 1–4 (`HM_NONUNIFORM_TG`, opt-in `HM_APPLE3`, narrow `fbRead` GMEM tuning, `quad_*` exposure); HARD NO-GO for global `Apple4+`/`Apple5+`, `HM_XR10=1` / 10-bit scanout, tile shaders/imageblocks, Argument Buffers Tier 2, ROGs, and `Apple6` SIMD-group.**

#### 1. `HakiosMetalDevice` Capability Audit (`featureProfile = 1` = `Apple2`)
- `_MTLDevice` (`apple-ref/16.7/ipsw/extract/Metal`) maps `featureProfile = 1` -> `Apple1 (1001)`, `Apple2 (1002)`, `Common1 (3001)`, `supportsPublicXR10Formats = YES`, `supportsProgrammableBlending = YES`, `supportsMemorylessRenderTargets = YES`, `argumentBuffersSupport = Tier1 (0)`, `readWriteTextureSupport = None (0)`, `supportsNonUniformThreadgroupSize = NO`, `supportsTileShaders = NO`, `supportsRasterOrderGroups = NO`, `supportsQuadGroup = NO`, `supportsSIMDGroup = NO` (`Apple6`).
- Overrides: `HM_CA_B3A8=1` answers `YES` to `Apple3 (1003)` for QuartzCore only (explicitly `0` in Safari/WebKit via GPU-11); `HM_VTMTS=0` answers `NO` to VideoToolbox (GPU-06); `HM_XR10=0` keeps `supportsExtendedXR10Formats = NO`; `maxThreadsPerThreadgroup = {1024,1024,1024}`, `maxBufferLength = 256 MiB`, `hasUnifiedMemory = YES`.

#### 2. iOS 16.7 Framework Queries (`apple-ref/16.7/`)
- **`QuartzCore`**: `Apple3` (`1003`) already active for `'b3a8'` via `HM_CA_B3A8=1`. Queries `supportsRasterOrderGroups` (`limits |= 0x1000`) and `supportsTileShaders` (`limits |= 0x800000`) — both flip to `YES` at `Apple4 (1004)` and emit tile shaders refused by `air_to_nir.c:2367`. `supportsExtendedXR10Formats = YES` promotes `550..555` to uncompressed 8 Bpp `BGRA10_XR` / `RGBA16Float`.
- **`CoreImage`**: `_CIMetalDeviceGetFeatures` (`0x194a5ab64`) reads `[1003, 1004, 1006, 1004]` directly from `supportsFamily:` without separately checking `supportsTileShaders`! Advertising `Apple4 (1004)` immediately triggers `newRenderPipelineStateWithTileDescriptor:` (`0x194a5b664`), `dispatchThreadsPerTile:` (`0x194a5cf30`), and `readWriteTextureSupport == Tier2` (`XMatting*`), breaking CoreImage.
- **`MPSCore` / `Espresso` (CoreML) / `NeutrinoCore`**: `MPSCore` ladders `Apple2 -> Apple3 -> Apple4` and checks `supportsQuadShufflesAndBroadcast` + `dispatchThreads:threadsPerThreadgroup:`. `Espresso` makes 19 `supportsFeatureSet:` calls (`4`/`7` = `Apple3`, `11` = `Apple4`). `NeutrinoCore` only checks up to `Apple3_v2 (7)`. `Photos`/`SpringBoard` need no Apple4+ queries.

#### 3. Adreno 620 (`a6xx_gen1`, 1 SP, 1 CCU, 512 KiB GMEM, 64-lane waves, no `has_getfiberid`) Mapping & Ranking
1. **GO — Non-uniform threadgroups (`HM_NONUNIFORM_TG`)**: Currently refused in `dispatchThreads:threadsPerThreadgroup:` (`0x2725c`). Clean Adreno mapping: round `groups = ceil(grid/tg)`, pass `threadsPerGrid` in unused `compute.cpp:349` driver-param slots `12..14`, lower `AIR_SV_THREADS_PER_GRID`, and emit barrier-safe NIR bounds guard. Zero UI render risk; unlocks `MPS`/`Espresso`/third-party compute.
2. **SELECTIVE-GO — Opt-in `Apple3` (`HM_APPLE3=0` default) + `supportsQuadShufflesAndBroadcast`**: Unlocks `Espresso`, `MPSCore` A9/A10 tier, `CoreImage` A9+, `NeutrinoCore`, and 4-lane hardware-exact `quad_*` ops (already lowered in `air_intrinsics.c:1516`) while keeping `HM_XR10=0`, `HM_VTMTS=0`, and Safari `HM_CA_B3A8=0`. Requires `v4` bench + QuartzCore pipeline table A/B before promoting.
3. **SELECTIVE-GO — GMEM auto-tuner for `<=5`-draw `fbRead` linear passes (`render.cpp:5302`)**: Programmable blending (`[[color(n)]]` -> `txf_ms_fb`) already works natively in GMEM and sysmem (`HM_FETCH_ORDER=1`, `HM_UBWC_MEMLESS=1`). Only `<=5`-draw `fbRead` chains on small linear intermediates (`<=8` tiles) are currently skipped by the `last <= 5` cutoff.
4. **NO-GO — Global `Apple4+`/`Apple5+` (`featureProfile = 5/6`)**: Immediately breaks `QuartzCore` & `CoreImage` via unimplemented tile shaders, imageblocks, and 3D IBO read-write textures.
5. **NO-GO — 10-bit `XR10` (`HM_XR10=1` + `HM_CA_DEEP_FB=1` + 10-bit MDP scanout)**: Apple's biased `XR10` encoding (`(code-384)/510.0`) has zero Adreno 620 / SM7250 MDP hardware support; forces uncompressed 8 Bpp `RGBA16Float` companions (2× BW, loses `HM_UBWC_DISPLAY=1` and `HM_UBWC_MEMLESS=1`: `+2–4 ms/fr`) plus **`3.84 ms` measured `xr_encode` write-back alone** — blowing the `11.1 ms` 90 Hz frame budget.
6. **NO-GO — Tile shaders/imageblocks, Read-Write Tier 2, ROGs, Argument Buffers Tier 2, `Apple6` SIMD-group**: Hardware-absent or 64-lane vs 32-lane mismatch on A620 (`a6xx_gen1`), zero or negative ROI on iOS 16.7 system workloads.
- 2026-12-04 23:57 GPU-12/antigravity [rtel12d (8B44402C)]: Phase 1 complete (Phase 1 Go/No-Go gate): full HakiosMetal capability + iOS 16.7 DSC + Adreno 620 audit recorded. GO: non-uniform threadgroups (HM_NONUNIFORM_TG); SELECTIVE-GO: opt-in HM_APPLE3 + quad_* + narrow fbRead GMEM tuning; NO-GO: global Apple4+/5+, XR10/10-bit scanout (3.84 ms xr_encode + 2x BW blows 11.1 ms budget), tile shaders, Tier-2 argbufs, ROGs, Apple6 SIMD. Stopped at Phase 1 gate awaiting approval.
- 2026-12-05 00:54 GPU-08/antigravity [rtel12d (8B44402C)]: starting Phase 2 (owner-approved): implementing HM_NONUNIFORM_TG + selective A/Bs (HM_APPLE3, HM_QUAD_OPS, HM_GMEM_FBREAD)

### Phase 2 Implementation, Hardware Verification & Selective A/B Results (2026-12-05, antigravity)

> **Final Outcome: `HM_NONUNIFORM_TG=1` PROMOTED (default ON); `HM_APPLE3=0`, `HM_QUAD_OPS=0`, `HM_GMEM_FBREAD=0` KEPT OPT-IN OFF after full on-device A/B.**

#### 1. Implementation (`task/GPU-08` `b34d1c73`, bundle `HakiosMetal.bundle` sha `62608c3cc4ff88ea`)
- **True non-uniform compute threadgroups (`HM_NONUNIFORM_TG=1`, default ON)**:
  - `phone/hmetal/upstream/include/hakios-metal/compute.hpp` & `src/compute.cpp`: added `uint32_t gridThreads[3]` to `compute::Options`, passed through `ir3_driver_params_cs.base_group_{x,y,z}` (`params[4..6]`).
  - `phone/hmetal/upstream/include/hakios-metal/compiler.hpp` & `src/compiler.cpp`: added `lowerNonUniformGrid(nir_shader*)` right after `nir_lower_compute_system_values(..., {.has_base_workgroup_id = false})`, loading exact `threadsPerGrid` from `nir_load_base_workgroup_id(&b, 32)`, rewriting `AIR_SV_THREADS_PER_GRID`, and emitting a barrier-safe `gid < tpg` guard (whole-body `if` for barrier-free kernels; per-write/atomic `if` for barrier/subgroup kernels). Cached separately under `kKernelNonUniformCacheTag = kKernelCacheTag - 1u` so uniform dispatches and all 6,696 cached CoreAnimation shaders remain untouched.
  - `phone/hmetal/upstream/include/hakios-metal/hakios_metal.h` & `src/c_api.cpp`: added `hakios_metal_cb_dispatch_threads(...)` with lazy `nonUniform` `CompiledKernel` compilation on `hakios_metal_kernel`.
  - `phone/hmetal/bench/plugin.py` (`HM_GPU08_EDITS`): wired `HM_NONUNIFORM_TG` (default `1`: `supportsNonUniformThreadgroupSize` + `dispatchThreads:threadsPerThreadgroup:`), plus opt-in A/B switches `HM_APPLE3` (default `0`, preserving Safari `HM_CA_B3A8=0` and `HM_VTMTS=0`), `HM_QUAD_OPS` (default `0`: `supportsQuadGroup` / `isQuadDataSharingSupported` / `supportsQuadShufflesAndBroadcast`), and `HM_GMEM_FBREAD` (default `0` in `src/render.cpp`: allows `<=5`-draw `fbRead` passes on linear targets `<=8` tiles into GMEM auto-tuner).
  - `phone/hmetal/upstream/tests/c_api_test.cpp`: added `c_api_nonuniform_dispatch_threads`.

#### 2. Host & On-Device Correctness Verification
- **Host test suite**: `408/408` unit, `16/16` transport, `216/216` e2e on both **A635** and **A620** (**0 failures**).
- **On-device Adreno 620 hardware test** (`gpu08bench` `13x7` non-uniform grid over `8x8` threadgroups):
  - `HM_NONUNIFORM_TG=1` (default): **`PASS (in-bounds bad=0/91, OOB clobbers=0/165)`** — every in-bounds thread received exact `gid` and exact `[[threads_per_grid]] == {13,7,1}`, and all 165 out-of-bounds canary slots were untouched.
  - `HM_NONUNIFORM_TG=0` (control): cleanly refused (`refused: 13x7x1 threads do not divide into groups of 8x8x1`).
- **`mosaic.sh` visual regression check**: **16/16 exact pixel match** across default (`HM_NONUNIFORM_TG=1`), `HM_GMEM_FBREAD=1`, and `HM_APPLE3=1 HM_QUAD_OPS=1`.

#### 3. Selective A/B Benchmarks on Phone (`rtel12d`, `kern.uuid 8B44402C-39D3-37DA-B171-588113F54FFB`)

**A. CoreImage & MPS microbench (`gpu08bench`, 3x interleaved medians, ms — lower is better):**

| Workload | Base (`A3=0 Q=0 FB=0`) | `HM_QUAD_OPS=1` | `HM_APPLE3=1` | `HM_GMEM_FBREAD=1` | `A3=1 Q=1 FB=0` | `A3=1 Q=1 FB=1` |
|---|---|---|---|---|---|---|
| NU `13x7` over `8x8` | PASS (0/91, 0/165) | PASS | PASS | PASS | PASS | PASS |
| CoreImage 512² blur+cc | `9.88` (9.82–10.23) | `10.39` (+5.2%) | `10.27` (+3.9%) | `11.44` (+15.8%) | `9.62` (vs `9.82`) | `9.80` (vs `9.82`) |
| MPS blur 512² | `2.87` (2.83–3.03) | `2.83` (-1.4%) | `2.96` (+3.1%) | `3.04` (+5.9%) | `2.92` (vs `2.88`) | `3.00` (vs `2.88`) |
| MPS GEMM 256² | `3.83` (3.82–3.86) | `3.89` (+1.6%) | `3.81` (-0.5%) | `3.81` (-0.5%) | `3.85` (vs `3.86`) | `3.80` (vs `3.86`) |

Compiled kernel logs confirmed CoreImage (`ciKernelMain`) and MPS (`D2F6H/V`, `F11H/V`, `U2P3F3H/V`, `MatrixMultiplyNN`) compiled identical pipelines under `A3=0/Q=0` and `A3=1/Q=1` — zero algorithmic speedup. `HM_GMEM_FBREAD=1` regressed CoreImage by `+15.8%` (`9.88 -> 11.44 ms`) from GMEM tile setup/resolve overhead on short `fbRead` passes.

**B. Full `pa fpsbench` v4 (3 runs each: `gpu12-slumber` baseline vs `gpu08-apple3-quad` with `*:HM_APPLE3=1` + `*:HM_QUAD_OPS=1`):**

| Phase | `gpu12-slumber` on-time / hitch / stall / lost/s | `gpu08-apple3-quad` on-time / hitch / stall / lost/s | Verdict |
|---|---|---|---|
| `pages` | `83.9%` / `308` / `11` / `247.2` | `84.8%` / `282` / **`21`** / `246.2` | Stalls +91% |
| `open` | `86.0%` / `8` / `0` / `148.5` | `86.3%` / `6` / `1` / `144.0` | Neutral (`gpu>vs 34.6 -> 42.5%`) |
| `close` | `94.5%` / `0` / `0` / `51.8` | `92.5%` / `0` / `0` / `69.8` | -2.0 pp |
| `open2` | **`55.4%`** / `13` / `0` / `348.1` | **`38.8%`** / **`29`** / `0` / **`445.2`** | **-16.6 pp regression** |
| `settings` | `98.4%` / `5` / `3` / `23.0` | `98.2%` / `3` / `0` / `18.8` | Neutral |
| `close2` | `94.4%` / `1` / `0` / `54.8` | `96.0%` / `1` / `0` / `40.3` | +1.6 pp |
| `cc` | `82.4%` / `72` / `29` / `221.3` | `84.8%` / **`88`** / **`33`** / `215.9` | Hitches +22% (`ring 14 -> 31`) |

**C. Maps & Safari check (`A3=1 Q=1` + `A3=0` control):**
- Under `A3=1 Q=1`: Maps `on-time 67.1%`, `gpu p50 6.4 ms` (no win vs GPU-12 `68.0%` / `6.4 ms`); Safari `on-time 89.8%`, `gpu p50 8.7 ms` (no win).
- Side finding: `Maps` (`VectorKit`) logged `refused: ... a stencil test with no stencil attachment` under `A3=1`, and a control run at `A3=0` (`Maps 5480`) reproduced the exact same `7,145` refusals in 11s — confirming this is a pre-existing `Maps` stencil-without-attachment quirk unrelated to `HM_APPLE3` (logged to `docs/learnings/gpu.md` for future follow-up).

#### 4. Final Decisions & Smoke Check
- **Promoted (default ON)**: `HM_NONUNIFORM_TG=1` (true non-uniform compute dispatch on Adreno 620, zero UI impact, 100% host + hardware pass).
- **Kept opt-in (`0`)**: `HM_APPLE3=0` (regresses `v4` `open2` by `-16.6 pp` and doubles `pages` stalls without speeding up CoreImage/MPS), `HM_QUAD_OPS=0` (no standalone CoreImage/MPS gain), `HM_GMEM_FBREAD=0` (`+15.8%` slower CoreImage).
- **Final state & smoke**: Reverted temporary `*:HM_APPLE3` and `*:HM_QUAD_OPS` overrides; `state diff` shows `0` GPU-08 drift and `0` GPU-08 temp overrides; `metal: all on hm` (`HakiosMetal.bundle` `sha 62608c3cc4ff88ea`), `0` `cs_invalid_page`, `0` panics/GPU faults, `kern.sweet_gpu_dcvs=1` + `kern.sweet_gpu_slumber=1`, `backboardd`/`SpringBoard`/`CommCenter` running, display awake & frames moving, `nettest` HTTP 200, `gpu08bench` `NU 13x7` `PASS` on final config.
- 2026-12-05 01:39 GPU-08/antigravity [rtel12d (8B44402C)]: merged (eb1a581d): HM_NONUNIFORM_TG=1 default ON (408/408+216/216 host/e2e, mosaic 16/16, Adreno 620 13x7 PASS 0/91 bad 0/165 OOB); HM_APPLE3/HM_QUAD_OPS/HM_GMEM_FBREAD A/B-tested and kept opt-in 0 (open2 -16.6pp, CI +15.8%)
