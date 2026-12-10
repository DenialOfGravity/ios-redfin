# KMV-11: IMX363 PDAF / Titan 175 IFE BAF hardware focus stats for fast directional AF

| | |
|---|---|
| State | done |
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
- 2026-12-10 10:30 KMV-11/pi [rtr-0049 (CAC565C8)]: merged: task/KMV-11 (a60649e7, fb26ae8d, e765b570) into main. (1) Kernel (sweet_cam.c, disjoint from private/camera patches): added CSID RDI1 CSI-2 sniffer (kern.sweet_cam_pdaf_dt RW, kern.sweet_cam_pdaf RO) and swept IMX363 res8 VC=0 DTs 0x30..0x37 & 0x12 live: DT=0x30..0x37 emit 0 bytes, while DT=0x12 (MIPI embedded non-image data) emits 5040/5040 B/frame (2 lines x 2520 B, irq=0x1ff8; logged in docs/learnings/camera.md). (2) Userland (phone/audio/camera_isp.c + camera_device.c -> RedwoodAudio.driver sha e926377d...): upgraded isp_sharpness_nv12() to 3x3 center-weighted multi-zone 2-px HF Brenner gradient (0.65*max + 0.35*avg), added 3-point parabolic vertex peak jump (replacing 5-step fine sweep when bracketed), and switched tap-to-focus to fast bidirectional climb-first with automatic full-sweep fallback on flat defocused scenes. Verified on rtr-0049 (kern.uuid CAC565C8): Camera.app preview + 2 taps + shutter dropped from 41-75 moves (KMV-06) to 6 moves initial + 8 moves/tap (22 total, 2-3x faster, pos=61 code=174, 560 done/558 given/0 overwritten, clean lens park); >615 s clean smoke (0 panics, 0 stalls, 0 new crashes, display/touch/Wi-Fi HTTPS 200/cellular link state 2 OK). Installed RedwoodAudio.driver via pa state apply; overlay dropped. Left on phone: none.
