# DSP-06: AppleM2ScalerCSCDriver on SM7250 VIG1 + WB2 + CDM0

| | |
|---|---|
| State | done |
| Owner | DSP-06/gemini |
| Branch | `task/DSP-06` (worktree `~/wt/DSP-06`) |
| Priority | - |
| Value / complexity | 4/5 / 4/5 |
| Phone use | heavy (RAM boots, VideoToolbox / AppleJPEG / Photos / Camera test passes) |
| Owner needed | yes: video/JPEG/Camera eyeball test pass |
| Depends on | DSP-05 (M2Scaler WB2+CDM0 hardware proof GO on `rdsp05d`, `b768c290`) |
| Related | GPU-07 (IOSurfaceAccelerator ABI audit), DSP-04, DSP-05; `pa learnings display` |
| Kernel changes | new IOKit driver (`AppleM2ScalerCSCDriver` / `IOSurfaceAccelerator` user client) + RW MDP SMMU slot support in `xnu/src/bsd/dev/sweet_vmmu.c` |

## Problem

`GPU-07` deferred `AppleM2ScalerCSCDriver` (`IOSurfaceAccelerator`) because Adreno 620 single-ring `RB0` caused UI stalls and both SM7250 `VIG` pipes were occupied by display scanout. `DSP-04` freed `VIG1`, and `DSP-05` proved the hardware memory-to-memory path **`VIG1 -> LM2 -> PP2 -> CTL1 -> WB2 (+ CDM0)`** end-to-end on real silicon (`rdsp05d`, `p mdp wb`):

- **T1 (`BGRA 64x64 -> 32x32` via `VIG1 QSEED3LITE -> LM2 -> PP2 -> CTL1 -> WB2`)**: `flush_rem=0`, ~0.27 ms HW time, exact pixel match (`TL=0xff0000`, `TR=0x00ff00`, `BL=0x0000ff`, `BR=0xffffff`), live panel `CTL0` untouched at 90 Hz.
- **T2 (`NV12 '420v' BT.709 64x64 -> 32x32 BGRA` via `VIG1 CSC_10BIT + QSEED3LITE -> WB2`)**: `flush_rem=0`, ~0.27 ms HW time, pixel match within ±1 LSB (`0xff0000`, `0x00ff01`, `0x0000ff`, `0xffffff`).
- **T3 (`BGRA 64x64 -> 32x32 NV12` via `VIG1 -> LM2 -> PP2 -> CDM0 (CSC_10BIT + CDWN2) -> WB2`)**: `flush_rem=0`, ~0.27 ms HW time, exact BT.601 limited match within ±1 LSB (`TL=(81,90,240)`, `TR=(144,53,34)`, `BL=(41,240,109)`, `BR=(235,128,128)`).

## Hardware & Architecture Notes (from DSP-05 + GPU-07)

1. **Confirmed SM7250 DPU 6.2 blocks (MDSS base `0x0ae00000`, already clocked):**
   - `VIG1` (`0x07000`, CSC_10BIT `+0x1a00`, QSEED3LITE `+0xa00`), `LM2` (`0x47000`), `PP2` (`0x72000`), `CTL1` (`0x02200`, `CTL_TOP=BIT(17)`, `CTL_WB_ACTIVE=BIT(2)`, `CTL_CDM_ACTIVE=BIT(0)`), `WB2` (`0x66000`, `WB_MUX=2`), `CDM0` (`0x7a200`, `CDM_MUX=2`).
   - **Hard register boundary:** `CDM_0` ends at `0x0ae7a428` (`len 0x228`; `CDM_MUX` is the last register at `+0x224`). Reading past `0x0ae7a428` triggers an AXI bus error / SoC reset.
   - **WB2 alpha fill:** Set `WB_DST_FORMAT |= BIT(14)` (`DST_ALPHA_X`) with `WB_ALPHA_X_VALUE = 0xff` when outputting XRGB/BGRA so alpha bytes are `0xff` instead of `0x00`.
   - **Completion signaling:** Wire `WB2_DONE` interrupt (or poll `MDP_INTR_STATUS` + `CTL1_FLUSH == 0`) instead of a fixed delay.
2. **MDP SMMU (`xnu/src/bsd/dev/sweet_vmmu.c`):**
   - Dynamic SMMU slots currently use `MDP_PTE_PAGE = (VM_PTE_PAGE | VM_PTE_RO)`. Add RW slot mapping (for WB2 destination IOSurfaces above 4 GiB or non-contiguous) and keep `sweet_surface_coh` cache sync clean.
3. **Critical ABI / fallback constraint (from `GPU-07`):**
   - `VideoToolbox` (`_FigRegisterIOSurfacePixelTransferCapabilityOnce`) and `AppleJPEG` (`_plugin_iosaccelerator_resize`) hard-fail with **no software fallback** if `AppleM2ScalerCSCDriver` opens successfully and then rejects a format, crop, 16.16 fractional offset, stripe, or scale ratio.
   - Before publishing `AppleM2ScalerCSCDriver` in IORegistry by default, cover the full baseline format/scale/crop matrix audited in `tasks/GPU-07.md` (including striped scaling for `> 2560 px` widths such as 4K, 16.16 `srcRect`, `BGRA`/`RGBA`/`420v`/`420f`/`2vuy`/`yuvs` + BT.601/BT.709 CSC, async Mach-port completions, and CPU fallback inside the driver for unsupported edge cases like 90° rotation or exotic formats so callers never hard-fail).
   - Gate default enable behind a boot-arg (e.g. `sweetm2scaler=0|1`) until the full VideoToolbox, AppleJPEG, Photos, Camera, and QuartzCore matrix passes.

## Goal

Ship a complete, zero-regression `AppleM2ScalerCSCDriver` (`IOSurfaceAccelerator`) backed by SM7250 `VIG1 -> LM2 -> PP2 -> CTL1 -> WB2 (+ CDM0)` (with in-driver striping/fallback for edge cases) that offloads VideoToolbox, AppleJPEG, and QuartzCore scaling/CSC off CPU and Adreno `RB0`.

## Steps

1. Add RW dynamic slot support in `sweet_vmmu.c` and real `WB2_DONE` interrupt/status completion on `CTL1` + `WB2` (`p mdp wb` latency should drop from ~2.3 ms with fixed delay to <0.5 ms).
2. Implement the `AppleM2ScalerCSCDriver` IOKit service & `IOUserClient` matching the `GPU-07` ABI (selectors 0..9, `IOSurfaceAcceleratorCapabilitiesDict`, async `IONotificationPort` completions), gated behind `sweetm2scaler=1`.
3. Implement full format & geometry coverage: `BGRA`/`RGBA`/`420v`/`420f` (BT.601 & BT.709, full & limited), `WB_DST_FORMAT BIT(14)` alpha-X, 16.16 fractional `srcRect` via QSEED3LITE init phase, horizontal striping for widths > 2560 px (4K), and safe in-driver fallback for unsupported transforms/formats (never return an unexpected error to VideoToolbox/AppleJPEG).
4. Test matrix: `vtdecode` / `vtenc_test` / `avplay`, Photos JPEG/HEIF thumbnails & zoom, Camera preview/photo/4K video, Safari video, and `fpsbench` (confirm zero UI regression while `CTL0` scans at 90 Hz).
5. Enable by default after owner video/JPEG eyeball pass and 10-min smoke test.

## Done when

- `AppleM2ScalerCSCDriver` passes VideoToolbox, AppleJPEG, Photos, Camera, and Safari video with zero hard-fails, zero colour/stripe artifacts, and zero `CTL0` display impact.
- Measurable CPU/latency win vs NEON CPU baseline on 1080p/4K scaling & CSC.
- `fpsbench` shows no regression vs `rdsp05d` baseline and 10-min smoke test passes.

## Result log
- 2026-12-05 22:07 DSP-06/gemini [rdsp05d (60B407F9)]: starting: auditing IOSurfaceAccelerator ABI, RW MDP SMMU slots, and WB2_DONE completion
- 2026-12-05 22:31 DSP-06/gemini [rdsp06a1 (94802A4F)]: Step 2 verified on rdsp06a1: WB2_DONE completion 34-68us (was 2.3ms), DST_ALPHA_X=0xff exact on T1/T2, T3 CDM NV12 exact, 64MB RW MDP SMMU slots at 0x40000000 ready
- 2026-12-05 23:31 DSP-06/gemini [rdsp06g (E155B2F2)]: rdsp06g verified: AppleM2ScalerCSCDriver live on SM7250 VIG1+LM2+PP2+[CDM0]+CTL1+WB2 with 64MB RW MDP SMMU slots + WB2_DONE IRQ; 159 HW frames (181 stripes) 0 timeouts 0 errors 0 SMMU faults; 1125x2436->787x1705 4.38ms (7.27x vs 31.86ms CPU), 4K->1080p striped 6.92ms, 1080p 420v<->BGRA 6.42-6.68ms; Camera 30fps rot90, Photos, Safari, vtdecode 60/60, vtenc_test 300/300, p mdp wb 34-88us all pass; DSP-07 Part A.1/A.2 + B.1/B.3 folded in; ready for owner eyeball
- 2026-12-06 00:12 DSP-06/gemini [rdsp06h (C2481E92)]: rdsp06h (C2481E92, 4a0a4bf0) verified: non-spinning WB2 wait (300us spin + 1ms IOSleep, 0 to), fast CPU fallback (1080p NV12->BGRA 9.3->26.3 fps, 32.7ms), permanent VIG1 isolation via restore-dma0 (vtdecode under p scanout 0: 75.0 fps HW, fb:vig1=0, CTL0 stays 0x01080000), dst->scanSlot RO fix, Photos DMA0 aux surface gate, DSP-07 B.4/B.5/B.6; m2test<->mdp wb 100% pass (446 HW / 468 stripes / 0 err / 0 smmu_flt)
- 2026-12-06 00:45 DSP-06/gemini [rdsp06h (C2481E92)]: Merged to main (47eba40b) and baselined to rdsp06h (949d2f28, kern.uuid C2481E92); removed /var/local/bin/m2test; STR-12 and GPU-16 spun off; DSP-07 Part A.1/A.2/B.1(IGC)/B.3-B.6 folded in.
