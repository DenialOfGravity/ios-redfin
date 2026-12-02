# GPU-07: Research & design: AppleM2ScalerCSCDriver (IOSurfaceAccelerator) backed by Adreno / DPU

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/GPU-07` (worktree `~/wt/GPU-07`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (hardware 2D scale/CSC offload for high-res video, camera, Photos, and IOSurfaceAccelerator callers) / 4/5 |
| Phone use | none for Phase 1 (research & ABI spec); heavy for Phase 2 (kernel prototype + benchmarks) |
| Owner needed | no |
| Depends on | GPU-06 (baseline numbers for `VTPixelTransferSession` NEON CPU vs `VTMetalTransferSession`) |
| Related | GPU-06, DSP-01, MED-01, MED-03, KMV-01 |
| Kernel changes | none in Phase 1 (research/design); commits on `task/GPU-07` in `xnu/src` if Phase 2 proceeds |

## Problem

Multiple iOS subsystems (`backboardd`, `SpringBoard`/`SplashBoard`, `VideoToolbox`, `AVFoundation`, `Camera`, `Photos`, `CoreImage`) probe the IORegistry for `AppleM2ScalerCSCDriver` via `IOSurfaceAccelerator` (`IOServiceMatching("AppleM2ScalerCSCDriver")`) to offload 2D image scaling, cropping, rotation, and YUV↔RGB color-space conversion (CSC). On Pixel 5 (SM7250), no such driver exists, so every match fails (`IOServiceMatching failed for: AppleM2ScalerCSCDriver`).

In **GPU-06**, routing `VTPixelTransferSession` away from Apple's buggy Metal fallback (`VTMetalTransferSession`, `HM_VTMTS=0`) to Apple's NEON CPU path (`VTPixelTransferNodeSoftware`) proved faster and cleaner for current UI workloads:
- `1125x2436 -> 787x1705` BGRA LQ: `38.90 ms` (Metal, buggy) → `38.02 ms` (NEON CPU, clean)
- `1125x2436 -> 787x1705` BGRA HQ: `58.74 ms` (Metal) → `31.86 ms` (NEON CPU, 1.84x faster)
- `1920x1080` `420v -> BGRA`: `44.53 ms` (Metal) → `2.41 ms` (NEON CPU, 18.5x faster)
- App-close `v4` bench (`close`): `81.0% -> 86.4%` on-time, max GPU `61.9 -> 20.1 ms`, hitches `8 -> 1` (by removing a ~40 ms compute dispatch from the A620 GPU ring).

However, leaving `AppleM2ScalerCSCDriver` unimplemented has long-term limits:
1. High-throughput media workloads (e.g. 4K30/4K60 video pipelines in `MED-01`/`MED-03`, Camera/Photos thumbnails and exports, multi-stream YUV scaling/CSC) pay CPU + thermal cost on NEON.
2. Any iOS framework or daemon that expects `IOSurfaceAccelerator` without a clean software fallback cannot run its intended path.
3. Because registering `AppleM2ScalerCSCDriver` globally causes almost every graphics/media daemon on iOS to switch to it immediately, an incomplete or GPU-ring-hogging implementation would cause wide regressions (broken pixel formats, colour errors, or reintroducing the app-close GPU stalls fixed in GPU-06).

## Goal

Conduct a disciplined **Phase 1 research & design study** (desk work first) to determine whether implementing an `AppleM2ScalerCSCDriver` IOKit service in XNU backed by SM7250 hardware (Adreno 620 GPU and/or SDE DPU writeback) is worthwhile, safe against OS-wide blast radius, and strictly better than the GPU-06 NEON CPU baseline — followed by a **Phase 2 gated prototype** only if Phase 1 produces a clear **Go** recommendation.

## Steps

### Phase 1 — Research & Architecture (desk work, no phone needed)

1. **Reverse-engineer the `IOSurfaceAccelerator` ↔ `AppleM2ScalerCSCDriver` ABI**:
   - Inspect `IOSurfaceAccelerator.framework`, `VideoToolbox`, `QuartzCore`, and `CoreImage` in the local iOS 16.7 dyld shared cache (`apple-ref/16.7/dsc`) to document:
     - Required IORegistry properties (`IOService` matching keys, capability properties queried at open time, supported pixel format lists / max dimensions / feature flags).
     - `IOUserClient` selectors, input/output struct layouts (`IOSurfaceAcceleratorTransformSurface`, `PrepareTransfer`, `TransferSurfaceWithSwap`, async notification ports, fence/semaphore args), and return codes (specifically which error codes cause callers to fall back cleanly to software without crashing).
   - Catalogue every system daemon that probes `AppleM2ScalerCSCDriver` (starting from `logs/` + dsc callers) and the exact pixel formats (`BGRA`, `420v`, `420f`, `P010`, compressed/UBWC, planar, etc.), colour matrices, rotations, and filter modes they request.
2. **Evaluate SM7250 hardware backends**:
   - **Option A — Adreno 620 (`SweetAdreno`) backend**:
     - Assess implementing a lightweight A620 2D blitter / compute shader path driven from the kernel (or a dedicated kernel-submitted command stream) with native UBWC + linear `IOSurface` support and `SweetSurfaceCoh` fence tracking.
     - Critically evaluate **GPU ring isolation / preemption** (A620 submit queues / priority levels): can `M2Scaler` jobs run at low priority / preemptably so they never stall `SpringBoard`/`backboardd` frames and never regress GPU-06's `close` (`20.1 ms` max GPU) or `pages` benchmarks?
   - **Option B — SM7250 SDE DPU Writeback (`WB`) + `VIG` pipe (`QSEED3LITE`)**:
     - Check SM7250 SDE hardware capabilities (`DSP-01` notes SM7250 has only 2 `VIG` pipes, `VIG0`/`VIG1`, max scaled linewidth 2560 px, already paired in Source Split for display composition): determine whether SM7250 even has an active SDE writeback block (`WB2`) and whether a `VIG` pipe can ever be safely time-shared without starving `DSP-01` 2-layer scanout.
   - **Option C — Selective / hybrid acceleration**:
     - Determine whether advertising restricted capabilities or returning a graceful fallback error for exotic transforms/formats lets us accelerate only the high-value cases (e.g. large `420v`/`420f`/BGRA scale+CSC) while keeping rare/complex cases on Apple's NEON CPU path.
3. **Write the Phase 1 design & Go/No-Go report**:
   - Compare projected latency, CPU/thermal savings, GPU ring contention, ABI maintenance burden, and OS-wide risk against the GPU-06 NEON CPU baseline (`2.41 ms` 1080p `420v->BGRA`, `31.86 ms` HQ downscale).
   - Define the exact minimal v1 scope (supported formats, transforms, sync model, `kern.sweet_m2scaler` kill-switch) if recommending **Go**, or document clearly why **No-Go** / defer (and what future bottleneck would reopen it).

### Phase 2 — Prototype & Validation (gated on Phase 1 Go decision)

4. Implement the minimal `AppleM2ScalerCSCDriver` `IOService` + `IOUserClient` in `xnu/src` behind `kern.sweet_m2scaler` (default `0` during bring-up).
5. Build a standalone `IOSurfaceAccelerator` test suite covering `BGRA`, `420v`, `420f`, crop/scale/rotate, UBWC vs linear surfaces, and pixel-diff verification against `VTPixelTransferNodeSoftware`.
6. Benchmark against the GPU-06 baseline:
   - Direct `VTPixelTransferSession` / `IOSurfaceAccelerator` latency (LQ/HQ downscale, 1080p & 4K `420v -> BGRA`, BGRA -> `420v`).
   - `v4` bench (`pa benchsum`) proving zero regression on `close` (`>= 86.4%`, max GPU `<= 20.1 ms`), `close2`, `pages`, `settings`, and `cc`.
   - Camera, Photos, Video playback, and App Switcher smoke test (`smoke.sh`, zero panics/crashes/artefacts).

## Done when

- **Phase 1 complete**: Design & feasibility report (ABI spec, caller/format matrix, Adreno vs DPU backend analysis, GPU preemption analysis, and explicit Go/No-Go recommendation) committed in `tasks/GPU-07.md` (or linked doc in `docs/`).
- **Phase 2 complete** *(only if Phase 1 recommends Go and owner approves)*: `AppleM2ScalerCSCDriver` merged and validated with clean pixel diffs, measurable win over GPU-06 NEON CPU on target workloads, and zero UI `v4` bench or visual regressions.

## Stop and report if

- Phase 1 finishes — **stop at the Go/No-Go gate** and present the design report and recommendation to the owner before writing kernel code for Phase 2.
- Analysis shows `IOSurfaceAccelerator` callers crash or misbehave (instead of falling back) when unsupported formats/flags return an error, making a partial driver unsafe.
- Adreno 620 cannot isolate `M2Scaler` jobs from `backboardd`/`SpringBoard` GPU frames without reintroducing app-close/scroll hitches, and SM7250 DPU writeback cannot coexist with `DSP-01`.

## Result log
