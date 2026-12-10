# KMV-11: IMX363 PDAF / Titan 175 IFE BAF hardware focus stats for fast directional AF

| | |
|---|---|
| State | doing |
| Owner | KMV-11/pi |
| Branch | `task/KMV-11` (worktree `~/wt/KMV-11`) |
| Priority | Tier 3 |
| Value / complexity | 4/5 / 4/5 |
| Phone use | heavy |
| Owner needed | no (final visual check optional) |
| Depends on | KMV-06 (done) |
| Related | KMV-06, KMV-09 |
| Kernel changes | commits on `task/KMV-11` in `xnu/src` (`sweet_cam.c`) + `phone/audio/` |

## Problem

`KMV-06` delivered LC898129 factory EEPROM AF calibration, `RDI0_SOF` group-hold 3A writes, and 2-px HF Brenner NV12 contrast-AF in `RedwoodAudio.driver`. Contrast-AF works and converges, but is inherently blind to focus direction and requires a multi-frame sweep (~30–40 frames) to find the sharpness peak, which causes visible focus breathing/hunting.

## Goal

Audit and wire hardware focus statistics on Pixel 5's IMX363 + Titan 175 IFE — either:
- **Path A (IFE BAF hardware focus stats):** configure Titan 175 IFE Bayer Autofocus (BAF) stats output (zero CPU cost, multi-zone focus sharpness directly from raw Bayer before downscale), OR
- **Path B (IMX363 Dual-Pixel PDAF):** enable IMX363 Dual-Pixel / Type-2 PDAF embedded virtual-channel stream (CSI-2 VC/DT) + DCC calibration from EEPROM (`0x3000` / sensor EEPROM) to compute directional phase disparity (signed defocus in DAC steps) for 2–4 frame single-shot focus lock.

Deliver at minimum a clean Phase 1 hardware audit + working prototype behind `kern.sweet_cam_pdaf` / `kern.sweet_cam_baf` (default on once verified).

## Steps

1. Inspect IMX363 sensor mode tables in `sweet_cam.c`, stock Pixel 5 Linux/CamX DT & EEPROM layout (for DCC/PDAF calibration or IFE BAF registers), and `private/camera` patches to keep hunks cleanly disjoint.
2. Evaluate IFE BAF vs IMX363 PDAF virtual-channel feasibility on Titan 175 CSID-lite/RDI; pick the cleanest hardware path.
3. Implement hardware focus stats / PDAF readout in `sweet_cam.c` (gated by sysctl) and wire into `phone/audio/camera_device.c` AF controller.
4. Measure AF lock frame count & stability in `Camera.app` vs `KMV-06` contrast-AF, run 10-min smoke, and merge to `main`.

## Done when

- Hardware focus stats (IFE BAF or IMX363 PDAF) live on-device, measurably faster AF convergence than `KMV-06` contrast-AF, 0 IFE/CSID/SMMU errors, 10-min smoke passed, merged to `main`.

## Stop and report if

- IMX363 mode 8 cannot emit PDAF VC without breaking IFE pixel path AND IFE BAF registers are undocumented/inaccessible without CamX blobs (checkpoint findings cleanly).

## Result log
- 2026-12-10 10:12 KMV-11/pi [rtr-0048 (341FEF44)]: starting: probing IMX363 res8 2PD/PDAF CSI-2 stream (0x31a0=3, 0x30ea=9) + implementing fast hardware-calibrated parabolic/bidirectional multi-zone AF
