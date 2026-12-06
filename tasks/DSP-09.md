# DSP-09: Display unlocked opportunities: DMA2 hardware corners, VIG0 10-bit P010 HDR scanout, and DS0/DS1 Display Zoom

| | |
|---|---|
| State | done |
| Owner | DSP-09/antigravity |
| Branch | `task/DSP-09` (worktree `~/wt/DSP-09`) |
| Priority | tier 3 of 4 |
| Category | Display / Kernel |
| Value / complexity | 4/5 (zero-CPU UBWC rounded corners on DMA2, 10-bit P010 HDR video scanout on VIG0, and DS0/DS1 Display Zoom logical canvas) / 4/5 |
| Phone use | medium-heavy (RAM boots, live MDP register/pipe checks, P010 test video, pmemsnap/pa shot verification) |
| Owner needed | light (optional final visual eyeball check on corners, HDR video color/highlights, and Display Zoom) |
| Depends on | DSP-07 (merged `e3fb5cec`, `rtr-0007`) |
| Related | DSP-04, DSP-05, DSP-06, DSP-07, DSP-08, GPU-08 |
| Kernel changes | commits on `task/DSP-09` in `xnu/src` (`SweetFramebuffer.cpp`, `SweetSurface.cpp`, `SweetSurface.h`) |

## Problem

Split out from `tasks/DSP-07.md` Part D ("Unlocked future opportunities"). Now that SM7250 DPU 6.2 1:1 DMA0/DMA1 Source Split + `DS0/DS1` destination scaling + `VIG0` dynamic `CSC_10BIT` + permanent `VIG1` isolation (`DSP-01`..`DSP-07`) are all merged and stable on `main`, three display-engine capabilities are unlocked but unimplemented:

1. **Part A — Zero-CPU hardware rounded corners on UBWC via `DMA2` (or `smart_dma` multirect):**
   - `sweet_scan_corners()` (`SweetFramebuffer.cpp:7148`) runs on CPU and is explicitly skipped whenever `s->ubwcLive` is true (`SweetFramebuffer.cpp:8251-8257`, `sweet_ubwc_st.corners++`) or `sAux.nl > 1`, so virtually all live UI frames lack hardware corner masking and any linear frame pays CPU write-combine overhead.
   - Because iOS 16.7 `IOMFBDisplay` caps normal UI at 2 layers (`DMA0`+`DMA1` or `VIG0`+`DMA0`), `DMA2` is idle on >99% of frames and can blend a static pre-rendered corner matte (ideally top+bottom strips via DPU 6.2 `smart_dma` time-multiplexed multirect `REC0`/`REC1` to minimize memory bandwidth) at the topmost LM blend stage (`MDP_BLEND_PREMUL_OVER`) with zero CPU cost per frame on UBWC, linear, NV12, and 2-layer frames.
2. **Part B — 10-bit P010 (`x420`/`xf20`) HDR video display scanout on `VIG0`:**
   - `VIG0` currently supports 8-bit NV12 (`420v`/`420f`) with dynamic BT.601/BT.709 `CSC_10BIT` (`DSP-07`), while 10-bit semi-planar YUV (`x420` = `kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange` / `xf20` = `...FullRange`, i.e. P010) and BT.2020/PQ/HLG metadata are not yet routed through `VIG0` (`SSPP_FORMAT` 10-bit unpacked/P010 fetch + BT.2020 `CSC_10BIT` + 10-bit path through `LM -> DSPP -> DS -> PP` and `SweetSurface` `ColorPrimaries`/`TransferFunction` attachments).
   - Also audit how iOS 16.7 (`VideoToolbox`, `AVFoundation`, `QuartzCore`, `IOMobileFramebuffer`) discovers 10-bit / HDR display & decode capabilities on `D22AP` (and whether `SweetVenus` HEVC Main10 decode produces `x420` or `TP10` UBWC).
3. **Part C — Dynamic logical canvas / iOS Display Zoom (`375 pt` / `360 pt` / `390 pt`) via `DS0/DS1`:**
   - `SweetFramebuffer.cpp` currently hardcodes a boot-time binary choice: `1125x2436` (`375 pt` via `DS0/DS1`) or `sweetfb_native=1` (`1080x2340`, `360 pt` 1:1).
   - Investigate iOS 16.7 Display Zoom (`IOMobileFramebuffer` canvas/timing modes, `BackBoardServices`/`SpringBoard` `display-zoom` / `scale`, and `DS0/DS1` dynamic `LM`/`DS` sizing) to support selectable or dynamic `360 pt` (`1080x2340`), `375 pt` (`1125x2436`), and `390 pt` (`1170x2532` — check DS0/DS1 downscale ratio & symmetric `LM` width constraints!).

## Goal

Design, implement, and verify each of Parts A, B, and C cleanly on SM7250 DPU 6.2 (`SweetFramebuffer.cpp` / `SweetSurface.cpp`), documenting any hard hardware or iOS `D22AP` gates discovered along the way (taking them one part at a time, verifying each on the phone with zero regressions).

## Steps

1. **Part A (DMA2 hardware rounded corners):**
   - Inspect `fCornerExt`/`fCornerCov`, `MDP_PIPE_DMA2`, `LM` blend stages, and SM7250 DPU 6.2 `DMA2` multirect (`smart_dma` `REC0`/`REC1` time-multiplexed) registers (confirm against Linux MSM DPU 6.2 / kernel reference).
   - Allocate a small static pre-rendered premultiplied-alpha corner mask buffer (mapped in `sweet_vmmu`), stage `DMA2` at the topmost LM stage when `sweet_scan.corners` is enabled and `DMA2` is free (`nl <= 2`), and keep CPU fallback only if `DMA2` is unavailable.
   - Verify live on UBWC 1-layer, 2-layer, and NV12 frames (`pa shot` / `pmemsnap` / klog `0` UBWC or SMMU errors, `0` dropped frames, CPU corner time `0`).
2. **Part B (10-bit P010 HDR video scanout on VIG0):**
   - Research SM7250 DPU 6.2 `VIG0` P010 (`SSPP_FORMAT` 10-bit unpack / `UNPACK_TIGHT` / `UNPACK_ALIGN_MSB`, `CSC_10BIT` BT.2020 matrices, `LM`/`DSPP`/`DS`/`PP` 10-bit precision, `S6E3HC2` panel 8-bit vs 10-bit DSC / dither) and `SweetSurface` `SetBulkAttachments` (`ColorPrimaries`, `TransferFunction`, `YCbCrMatrix`, `x420`/`xf20`).
   - Audit iOS 16.7 `QuartzCore` / `IOMobileFramebuffer` / `AVFoundation` / `SweetVenus` for 10-bit P010 / HDR video handoff on `D22AP` (note any `D22AP` HDR/EDR gates or `SweetVenus` Main10 limits).
   - Implement `VIG0` `x420`/`xf20` (P010) scanout + BT.2020 `CSC_10BIT` (plus safe fallback conversion if needed) and verify live with an on-device P010 (`x420`/`xf20`) `IOSurface` test tool (and real 10-bit HEVC playback if supported by `SweetVenus`/iOS).
3. **Part C (Dynamic logical canvas / Display Zoom via DS0/DS1):**
   - Audit how iOS 16.7 Settings -> Display & Brightness -> Display Zoom works on `D22AP` (`Preferences`, `UIKitCore`, `SpringBoard`, `IOMobileFramebuffer` `canvas-width`/`canvas-height` / `IOMFBDisplayModes` / `MobileGestalt`).
   - Check SM7250 `DS0/DS1` constraints for `360 pt` (`1080x2340`, 1:1 bypass), `375 pt` (`1125x2436`, `LM=563|563`), and `390 pt` (`1170x2532`, `LM=585|585`, scale ratio `1170/1080=1.083x` & `2532/2340=1.082x` — exact symmetric even halves!).
   - Implement flexible logical canvas configuration (and native iOS Display Zoom integration if supported on `D22AP`, or clean boot/runtime canvas mode switch if hard-gated), verify live with `pmemsnap`/`pa shot` and `fpsbench`.
4. **Integration & verification:**
   - Run 10-min smoke test + v4 `fpsbench` regression check, update `devices/redfin/device.conf` + `docs/devices/redfin.md` + learnings, merge `task/DSP-09` into `main` when ready.

## Done when

- **Part A:** Hardware `DMA2` rounded corners render cleanly on UBWC (and 2-layer/NV12) surfaces with `0` CPU corner work, `0` SMMU/UBWC errors, and `0` dropped frames.
- **Part B:** `VIG0` scans out 10-bit P010 (`x420`/`xf20`) with BT.2020 `CSC_10BIT` cleanly on hardware (verified with live P010 test + `pmemsnap`), and any iOS/panel HDR/EDR or `SweetVenus` Main10 boundaries are documented.
- **Part C:** Selectable/dynamic logical canvas (`360 pt` / `375 pt` / `390 pt`) via `DS0/DS1` works cleanly (and native iOS Display Zoom is wired up if not hard-gated on `D22AP`), verified with zero seam/SMMU/dropped-frame regressions.
- 10-min smoke test passes with no new crashes/panics and changes are merged cleanly to `main`.

## Stop and report if

- `DMA2` multirect or blend-stage configuration causes `CTL0` flush hang, SMMU faults, or frame drops on SM7250 DPU 6.2.
- 10-bit P010 or HDR advertisement triggers a `QuartzCore` `CA::HDRProcessorInternal` `brk #1` abort or `S6E3HC2` panel DSC mismatch.
- iOS 16.7 Display Zoom is hard-gated off on `D22AP` by `MobileGestalt` (in which case document the gate and deliver the kernel/DS0/DS1 multi-canvas support cleanly).

## Result log
- 2026-12-06 18:25 DSP-09/antigravity [rtr-0009 (4C0FD015)]: starting: Part A (DMA2 HW corners), Part B (VIG0 P010 HDR), Part C (DS0/DS1 Display Zoom)
- 2026-12-06 19:02 DSP-09/antigravity [rdsp09a (FC9F3A5D)]: merged: 0ddcacd4 (task/DSP-09 3b4c0c32) into main, promoted rdsp09a (FC9F3A5D, task_DSP-09-9da5f584f6) in state/redfin.toml (no drift, 11m smoke); Part A DMA2 SmartDMA TIME_MX HW corners (0 us CPU, UBWC/linear/NV12/2-layer, mdp-layers REC1), Part B VIG0 10-bit P010 (x420/xf20) + BT.2020 CSC_10BIT + SweetSurface CICP/EDR attachments + P010 fallback (90/90 HW + 4K fallback 0 drops; 8-bpc DSC & SweetVenus Main10 limits documented), Part C dynamic 320/360/375/390 pt canvas via DS0/DS1 + IOMFBSetCanvasSize sel 53 + p canvas / sweetfb_canvas (all 4 presets verified live 0 drops, D22AP Display Zoom MG gate documented); learnings L12-L14 recorded
