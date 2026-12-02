# GPU-08: Research & design: Metal Apple4+ / GMEM framebuffer fetch and XR10 10-bit support in HakiosMetal

| | |
|---|---|
| State | todo |
| Owner | unassigned |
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
