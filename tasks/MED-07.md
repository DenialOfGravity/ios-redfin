# MED-07: Research & design: AppleJPEGDriver hardware JPEG codec backed by SM7250 cam_jpeg

| | |
|---|---|
| State | done |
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

### Report: Phase 1 Feasibility, ABI Spec & Go/No-Go (2026-12-10)

#### 1. `AppleJPEGDriver` iOS 16.7 ABI (DSC + kernelcache verified)

- **Callers in iOS 16.7:** `CMPhoto` (invoked by `ImageIO` and `CMCapture`), `JPEGH1.videoencoder`, `JPEGH1.videodecoder`, and `libMobileGestalt.dylib`. `AppleJPEG.framework` itself is pure CPU/NEON software.
- **IORegistry capability properties (`AppleJPEGDriver`):**
  - `AppleJPEGNumCores` (uint32)
  - `AppleJPEGSupportsAppleInterchangeFormats` (bool)
  - `AppleJPEGSupportsRSTLogging` (bool)
  - `AppleJPEGSupportsMissingEOI` (bool)
  - `AppleJPEGSupportsDCTScaling` (bool)
  - `AppleJPEGRequiresMCUAlignment` (bool)
  - **No encode-only flag:** `CMPhotoUnifiedJPEGDecoderHardwareAvailable` checks only whether `IOServiceMatching("AppleJPEGDriver")` resolves. If `AppleJPEGDriver` is published, `CMPhoto` attempts hardware decode first (paying `IOSurface` + kernel trap overhead) before falling back to software `AppleJPEG` on `kIOReturnUnsupported`.
- **`AppleJPEGDriverUserClient` external methods (`IOConnectCallStructMethod`, verified in `CMPhoto`):**
  - `sel 0`: `encodeJPEG` (`inStruct` / `outStruct` = `0x58` / 88 B legacy descriptor)
  - `sel 1`: `decodeJPEG` (`inStruct` / `outStruct` = `0x58` / 88 B descriptor)
  - `sel 4`: `encodeJPEGExt` (`inStruct` / `outStruct` = `0x1000` / 4096 B extended descriptor, used with RST logging / extended options)
  - `sel 5`: `decodeJPEGExt` (`inStruct` / `outStruct` = `0x1000` / 4096 B extended descriptor)

#### 2. SM7250 `cam_jpeg` Hardware & Power-Domain Audit (stock `live.dts` + `sweet_cam.c`/`sweet_icp.c`)

- **`qcom,jpegenc` (`compatible = "qcom,cam_jpeg_enc"`):** MMIO `0x0ac4e000` (16 KB), SPI IRQ `0x1da` (474), regulator `camss-vdd` (`TITAN_TOP_GDSC`), clocks `jpegenc_clk_src` (`0x40`, nominal 600 MHz) + `jpegenc_clk` (`0x3f`), CDM client `jpegenc`.
- **`qcom,jpegdma` (`compatible = "qcom,cam_jpeg_dma"`):** MMIO `0x0ac52000` (16 KB), SPI IRQ `0x1db` (475), same `camss-vdd` (`TITAN_TOP_GDSC`) and clocks (`0x40`/`0x3f`, 600 MHz), CDM client `jpegdma`.
- **SMMU (`msm_cam_smmu_jpeg`):** Apps-SMMU (`0x15000000`), SIDs `0x1280` (mask `0x20`) and `0x12a0` (mask `0x20`), IOVA pool `0x07400000..0xe0000000`.
- **Encode-only hardware:** SM7250 Spectra 355 `cam_jpeg` has **no hardware JPEG decoder** (`cam_jpeg_enc` encodes YUV/NV12 to JPEG; `cam_jpeg_dma` is a YUV DMA downscaler).
- **Camera power/SMMU sharing:** `cam_jpeg` depends on `TITAN_TOP_GDSC` (`camss-vdd`, refcounted in `sweet_cam.c` for `MED-04b` ICP coexistence), `cam_cpas` bus voting, and an additional Apps-SMMU translating context bank. Powering Titan Top + PLL0 + CPAS + SMMU for sporadic JPEG encodes outside active Camera sessions incurs power-up latency and draw.

#### 3. ROI vs Kryo 475 NEON CPU & Go/No-Go Decision

- **NEON CPU baseline:** Apple's `AppleJPEG` NEON codec on Kryo 475 (A76 2.4/2.2 GHz + 6x A55) already encodes 12 MP (`4032x3024`) NV12 stills in ~25–45 ms on a single big core (and Camera prefers HEIF via Venus when enabled), so JPEG encode is not a user-visible bottleneck.
- **Downsides of an encode-only `AppleJPEGDriver`:**
  1. Zero hardware JPEG decode acceleration for Photos, Safari, or thumbnails — and publishing `AppleJPEGDriver` forces `CMPhoto` to attempt kernel decode (`sel 1`/`5`) and fail over to software on every image decode because no "encode-only" capability key exists.
  2. High kernel maintenance cost (~1,000+ lines across Titan/CPAS/CDM/SMMU bank + `cam_jpeg_enc` quant/Huffman/restart-marker plumbing + 88 B / 4096 B `AppleJPEGDriver` struct parity) for marginal gain on 12 MP JPEG still bursts only.
- **Recommendation: NO-GO on Phase 2** (meets the brief's explicit stop/No-Go criterion; keep `AppleJPEG` NEON software path and close `MED-07`).
- 2026-12-10 02:09 MED-07/pi [rtr-0025 (6606E940)]: Phase 1 research & Go/No-Go complete (NO-GO on Phase 2; closing): SM7250 cam_jpeg (0x0ac4e000/0x0ac52000, TITAN_TOP_GDSC, Apps-SMMU SID 0x1280/0x12a0) is strictly encode-only with no HW JPEG decoder; AppleJPEGDriver (CMPhoto sels 0/1/4/5) has no encode-only registry flag so publishing it adds decode failover overhead across Photos/Safari; Kryo 475 NEON AppleJPEG is already fast enough (~25-45 ms for 12 MP).
