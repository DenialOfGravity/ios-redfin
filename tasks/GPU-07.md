# GPU-07: Research & design: AppleM2ScalerCSCDriver (IOSurfaceAccelerator) backed by Adreno / DPU

| | |
|---|---|
| State | done |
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

### Phase 1 Research & Design Report (2026-12-04, antigravity)

> **Verdict: NO-GO / DEFER** — Do **not** implement `AppleM2ScalerCSCDriver` in Phase 2.
> All three stop-conditions triggered during iOS 16.7.16 binary & SM7250 kernel analysis:
> 1. **Unsafe partial fallback (Option C fails):** Once `AppleM2ScalerCSCDriver` matches, `VideoToolbox` unconditionally registers 19+ baseline format pairs (`420v`, `420f`, `BGRA`, `422f`, `422v`, `444v`, `444f`, `L565`, `l10r`, `RGhA`) before checking optional capability keys, and **neither `VideoToolbox` nor `AppleJPEG` falls back to NEON software when `IOSurfaceAcceleratorTransformSurface` returns a non-zero `IOReturn`**.
> 2. **Adreno 620 ring contention (Option A blocked):** `SweetAdreno` (`sweet_a6xx.c`, `SweetAccelerator.cpp:1375`, `SweetSurfaceCoh.cpp:82`) is strictly **single-ring (`RB0`), FIFO, non-preemptible**. Submitting `M2Scaler` work onto `RB0` reintroduces the exact app-close GPU stall eliminated in GPU-06 (`close` max GPU `61.9 -> 20.1 ms`, on-time `81.0% -> 86.4%`), while adding `0.85–1.9 ms` of `dc civac` cache coherency overhead against a NEON CPU baseline that already runs 1080p `420v -> BGRA` in **`2.41 ms`**.
> 3. **SM7250 DPU writeback conflict (Option B blocked):** SM7250 (`lito`) has only **2 `VIG` pipes** (`VIG0`/`VIG1`, max scaled linewidth `2560 px`; `DMA0-2` lack scaler & YUV CSC). Both `VIG0` and `VIG1` are occupied by `DSP-01` 2-layer Source Split scanout (`kern.sweet_mdp_layers=1`) on the exact workloads (`Photos`, `Camera`, video) that need scaling; `WB2` (`+0x65000`) cannot scale/CSC without a `VIG` pipe, cannot scale 4K (`3840 > 2560`) in one pipe, and time-sharing `VIG1` across 90 Hz `CTL0` TE boundaries costs `16–22 ms` round-trip.

#### 1. `IOSurfaceAccelerator` <-> `AppleM2ScalerCSCDriver` ABI (iOS 16.7.16 DSC + kernelcache)
- **Matching & Open**: `IOSurfaceAcceleratorCreate` matches `IOServiceMatching("AppleM2ScalerCSCDriver")` (or `"AppleSRSDriver"` if `"Sharpener"` property set) and opens `IOServiceOpen(service, task, type=0, &connect)`. Missing service returns `0xe00002c0` (`kIOReturnNoDevice`).
- **IORegistry Properties**: `IOSurfaceAcceleratorCapabilitiesDict` (min/max src/dst dimensions, `MaxHUpscale/Downscale`, `MaxVUpscale/Downscale`, `IOSurfaceAcceleratorScalerVersion`, 6 custom polyphase filter tap/phase/coeff keys, `HDR`, `IdentityCSC`, `Rotation`, `DirectionalScaling`, `Tiling`, `FractionalXYOffsetsSupported`, `ColorManager`, `HistogramValues`, plus 20+ optional `IOSurfaceAcceleratorFormatIn/Out*` keys) and `PerformanceStats`.
- **`IOUserClient` Selectors (0..9)**:
  - `0`: `CaptureSurface` (`0x40` B struct)
  - `1`: `TransformSurface` / `BlitSurface` / `TransferSurface` / `ConditionalTransferSurfaceWithSwap` (**`0x170` = 368 B** `TransformSurfaceData`: `srcSurfaceID` `+0x00`, `dstSurfaceID` `+0x04`, 24 B async `completion` `+0x08`, `optionsFlags` `+0x20`, 16.16 fixed-point `srcRect[4]` `+0x28`, integer `dstRect[4]` `+0x58`, `alphaOverride` `+0x68`, `BorderFill` `+0x6c`, `writeOnly[4]` `+0x8c`, `Histogram` `+0x9c`, `histogramBins[8]` `+0xb0`, 4×40 B `CommEntry` `+0xd0`)
  - `2`/`3`: `AbortTransfers`/`AbortCaptures` (0 scalars)
  - `4`: `SetCustomFilter` (`0x20` B struct: 6×`u32` + user ptr)
  - `5`: `GetID` (0 in, 1 scalar out); `6`: profiler db; `7`: `ConfigurePerformanceStats` (1 scalar); `8`: `KernelTests` (`0xfa8` B); `9`: `GetHistogram` (`0x08` B user ptr).
  - `TransferSurfaceWithSwap` (`0x1d3c22f18`) and `BlitSurfaceWithSwap` (`0x1d3c22f3c`) are no-ops returning `0`. Async completion uses `IONotificationPort` via `IOConnectSetNotificationPort(connect, 0, machPort, 0)`.

#### 2. Callers & Failure Semantics
- **Probed by 19 DSC frameworks** (`VideoToolbox`, `QuartzCore`, `ImageIO`, `AppleJPEG`, `CMCapture`, `CMPhoto`, `VideoProcessing`, `WebCore`, `MobileIcons`, `AirPlaySupport`, `AVD.videodecoder`, `CMImaging`, `Portrait`, `MediaAnalysis`, `Vision`, `VisionCore`, `AppleCVA`, `FRC`, `HDRProcessing`, `CoreRE`); `SpringBoard` (2,340 probes) and `backboardd` (2,144 probes) in live logs.
- **`VideoToolbox`** (`_FigRegisterIOSurfacePixelTransferCapabilityOnce` `0x194cc85a4`, `__VTPixelTransferSessionTransferImage` `0x194d20598..0x194d2077c`): unconditionally registers 19+ baseline format pairs on `Create` success; returns transfer error or `-12905` (`kVTPixelTransferNotSupportedErr`) with **no fallback to `VTPixelTransferNodeSoftware`**.
- **`AppleJPEG`** (`_plugin_iosaccelerator_resize` `0x1d3becda8`): uses striped `16.16` partial scaling and hard-fails with error `1` on any non-zero `IOReturn`.
- **`QuartzCore`** (`CA::HDRProcessorInternal` `0x188465c6c`, `0x188467d80`): aborts (`brk #1`) if `HDR` is advertised and `Create` fails.
- **`CMCapture`/`VideoProcessing`/`CMPhoto`**: require custom polyphase filters (Selector 4) and async Mach-port completions.

#### 3. Reopen Conditions
Keep GPU-06 (`HM_VTMTS=0` + `kern.sweet_surf_coh=2`) + DSP-01 (`kern.sweet_mdp_layers=1`) as the permanent design. Reopen only if (1) profiling of 4K30/4K60 Camera (`MED-01`) or 4K video export proves NEON CPU CSC/scaling is a real >10 ms/fr bottleneck, AND (2) either a narrow userspace offload is used (preferred) or Adreno 620 hardware multi-ring preemption (`RB0` high-priority UI + `RB1` preemptible background) is built first.
- 2026-12-04 23:57 GPU-12/antigravity [rtel12d (8B44402C)]: Phase 1 complete (NO-GO / DEFER): full IOSurfaceAccelerator/M2Scaler ABI + SM7250 DPU/A620 audit recorded. All 3 stop conditions hit (VT/AppleJPEG hard-fail on partial errors, A620 single-ring RB0 would undo GPU-06, SM7250 VIG0/VIG1 occupied by DSP-01 + 2560px max linewidth). Stopped at Phase 1 gate.
- 2026-12-05 22:38 audit/gemini [rdsp06a1 (94802A4F)]: Phase 1 research complete (NO-GO under DSP-01); Phase 2 unblocked by DSP-04/DSP-05 (VIG1 free, WB2+CDM0 proven) and spun out to DSP-06
