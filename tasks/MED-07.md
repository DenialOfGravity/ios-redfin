# MED-07: Research & design: AppleJPEGDriver hardware JPEG codec backed by SM7250 cam_jpeg

| | |
|---|---|
| State | doing |
| Owner | MED-07/pi |
| Branch | `task/MED-07` (worktree `~/wt/MED-07`) |
| Priority | tier 4 of 4 |
| Value / complexity | 2/5 (hardware JPEG offload for 12 MP Camera bursts & Photos; Kryo 475 NEON CPU JPEG is already fast) / 4/5 |
| Phone use | none for Phase 1 (research & benchmark planning); heavy for Phase 2 (SM7250 cam_jpeg bring-up + tests) |
| Owner needed | no |
| Depends on | nothing |
| Related | MED-04a, MED-04b, GPU-07, KMV-01 |
| Kernel changes | none in Phase 1; commits on `task/MED-07` in `xnu/src` if Phase 2 proceeds |

## Problem

iOS `ImageIO` / `AppleJPEG` probes the IORegistry for `AppleJPEGDriver` to offload JPEG encode and decode to dedicated hardware. On redfin, `AppleJPEGDriver` is absent, so all JPEG encoding and decoding falls back to software CPU (`libJPEG` / NEON inside `ImageIO`).

Pixel 5 (SM7250) contains dedicated Qualcomm camera JPEG hardware (`cam_jpeg_enc` and `cam_jpeg_dma`, part of the Titan 17x / Spectra 355 camera subsystem). However, it is currently unknown:
1. Whether software NEON JPEG on Kryo 475 is actually a measurable bottleneck anywhere on redfin (e.g., 12 MP Camera still capture/bursts, Photos thumbnailing, Safari large image decode), and
2. Whether SM7250's `cam_jpeg` block supports both encode and decode (Qualcomm `cam_jpeg` is primarily a YUV→JPEG hardware encoder + DMA scaler, not necessarily a full arbitrary-JPEG decoder) and whether its clocks/GDSCs/SMMU context bank can be powered independently of the Camera IFE/ICP pipeline (`MED-04a`/`MED-04b`).

## Goal

Conduct a **Phase 1 feasibility & ROI study** to measure the real CPU JPEG baseline on redfin, reverse-engineer `AppleJPEGDriver`'s `IOUserClient` ABI, verify SM7250 `cam_jpeg` hardware capabilities (encode vs decode, SMMU/power domain sharing with Camera), and make a clear **Go / No-Go** recommendation before writing any kernel driver code.

## Steps

### Phase 1 — Research & Feasibility (desk work + optional lightweight CPU JPEG baseline)

1. **Reverse-engineer `AppleJPEGDriver` IOKit ABI**:
   - Inspect `AppleJPEG` / `ImageIO` in the iOS 16.7 dyld shared cache (`apple-ref/16.7/dsc`) to document:
     - `IOServiceMatching("AppleJPEGDriver")` properties and capabilities (separate encode vs decode advertisement, max dimensions, supported pixel formats like `420f`/`420v`/`BGRA`, subsampling, restart markers, EXIF/quant-table handling).
     - `IOUserClient` selectors, `IOSurface` input/output descriptors, and fallback behaviour when decode or an unsupported subsampling mode returns `kIOReturnUnsupported`.
2. **Inspect SM7250 `cam_jpeg` hardware from the device tree & stock kernel docs**:
   - Check SM7250 DT (`cam_jpeg_enc`, `cam_jpeg_dma`) for MMIO base, IRQ, clocks, GDSC (`CAM_CC_TITAN_TOP_GDSC` / `JPEG` GDSC), and SMMU SIDs.
   - Verify whether SM7250 `cam_jpeg` is **encode-only** (typical on Qualcomm Spectra) or also has hardware decode, and confirm whether powering `TITAN_TOP_GDSC` conflicts with our active Camera driver (`MED-04a`/`MED-04b`/`KMV-06`).
3. **Evaluate ROI vs NEON CPU**:
   - Measure (or estimate from known Kryo 475 timings) 12 MP (`4032x3024`) NV12→JPEG encode and JPEG→BGRA decode times in `ImageIO` on redfin.
   - Compare against `cam_jpeg_enc` throughput + GDSC power-up/SMMU map overhead.
4. **Write the Phase 1 Go/No-Go report** in `tasks/MED-07.md`.

### Phase 2 — Prototype & Validation (gated on Phase 1 Go)

5. Implement `AppleJPEGDriver` (encode-only or encode+decode per Phase 1) in `xnu/src` behind `kern.sweet_jpeg` (default `0` during bring-up), coordinating power/clock refcounting cleanly with the Camera subsystem.
6. Validate bit-accurate / PSNR-verified JPEG outputs across resolutions and subsampling modes, measure 12 MP Camera burst capture and Photos export latency/CPU, and verify zero Camera GDSC/SMMU regressions.

## Done when

- **Phase 1 complete**: `AppleJPEGDriver` ABI spec, SM7250 `cam_jpeg` hardware/power-domain analysis, CPU baseline comparison, and Go/No-Go decision committed to `tasks/MED-07.md`.
- **Phase 2 complete** *(if approved)*: Merged with verified JPEG test suite, measurable win on 12 MP encode/bursts, and zero Camera/Photos regressions.

## Stop and report if

- Phase 1 finishes — **stop at the Go/No-Go gate** before writing kernel code.
- SM7250 `cam_jpeg` is encode-only and NEON CPU 12 MP encode is already fast enough (e.g. `< 30–50 ms`) that powering `TITAN_TOP_GDSC` + maintaining a kernel JPEG driver is poor ROI — recommend **No-Go / defer**.
- `TITAN_TOP_GDSC` / Camera SMMU sharing creates unsafe lock/power races with `MED-04b` / `KMV-06`.

## Result log
- 2026-12-10 02:07 MED-07/pi [rtr-0025 (6606E940)]: starting Phase 1 research: AppleJPEGDriver ABI, SM7250 cam_jpeg DT/hardware audit, and ROI vs NEON CPU
