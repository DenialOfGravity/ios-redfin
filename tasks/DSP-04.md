# DSP-04: Destination scalers (DS0/DS1) for a 375 pt canvas with both VIG pipes free

| | |
|---|---|
| State | done |
| Owner | DSP-04/claude |
| Branch | `task/DSP-04` (merged `4d1b9652`) |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (375 pt iPhone X canvas with 1:1 DMA scanout & both VIG pipes free) / 3/5 |
| Phone use | heavy (pmem DS0/DS1 probe, live write test, RAM boots, fpsbench) |
| Owner needed | yes (eyeball check of centre seam & scaling artefacts) |
| Depends on | DSP-02 (DMA0/DMA1 Source Split) |
| Related | DSP-01, DSP-02, DSP-03, DSP-05, DSP-06 |
| Kernel changes | `xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp` (`3e9c7ed6`), `tools/agent/redfin-fpsbench.sh` (`8b29f9c0`) |

## Problem

DSP-02 freed VIG0/VIG1 by running 1:1 DMA0/DMA1 scanout at native 1080x2340 (360 pt), but iOS 16.7.16 iPhone X userland hits 320 pt/SE layout fallbacks (Control Center off-centre, UIKit status-bar override needed). Returning to the stock 375 pt 1125x2436 canvas via VIG scaling would consume VIG0/VIG1 again.

## Goal

Use SM7250's LM-output destination scalers (`DS0`/`DS1`, QSEED3LITE v0x3000 at `0x0ae61000`/`0x0ae61800`/`0x0ae62000`) to downscale the `1125x2436` canvas mixed by `LM0`/`LM1` (`563x2436` each) to the `1080x2340` panel while keeping full-canvas UI layers 1:1 on `DMA0`/`DMA1` and leaving both `VIG0` and `VIG1` free.

## Steps

1. Read-only `/dev/pmem` probe of `DS_TOP`/`DS0`/`DS1` to verify clocking and QSEED3LITE version.
2. Live poke write test downscaling `LM0`/`LM1` output through `DS0`/`DS1`.
3. Wire `sweet_mdp_ds_mode` (`sweetmdpds=0` A/B fallback) in `SweetFramebuffer.cpp`, verify on RAM boot (`rdsp04b`), run fpsbench + smoke test + owner eyeball check, and merge to `main`.

## Done when

- `1125x2436` canvas scans out 1:1 on `DMA0`/`DMA1` and downscales via `DS0`/`DS1` with `VIG0`/`VIG1` free.
- Owner confirms no centre seam or scaling artefacts, 30+ min smoke test passes, and merged to `main` (`4d1b9652`).

## Stop and report if

- `DS0`/`DS1` hardware cannot downscale `LM0`/`LM1` output or hangs `CTL0`.

## Result log
- 2026-12-05 16:51 DSP-04/claude [rdsp02d (218D689C)]: Read-only probe on rdsp02d (218D689C) via /dev/pmem, screen on, no faults after: MDP dest-scaler top 0x0ae61000 HW_VERSION(+0x10)=0x10000000, OP_MODE(+0x00)=0 (DS0/DS1 off, unused by ABL). DS0 0x0ae61800 and DS1 0x0ae62000 each hold a QSEED block identical in layout to VIG0+0xa00: version 0x3000 (QSEED3LITE, same as VIG), reset defaults (steps 0x200000, enable bit clear, +0x04=0x61000000). So: present, clocked, readable, same scaler type our kernel already programs on VIG. Not yet shown: that DS downscale works on the LM output path (needs a write test: DS_TOP op-mode + per-LM QS steps 563->540 / 2436->2340 with LM width = canvas half). Dumps: logs/ds-probe-1205/. Next: owner go for the write test (p mdp take/restore, display may blank until restore).
- 2026-12-05 17:00 DSP-04/claude [rdsp02d (218D689C)]: Write test PASSED on rdsp02d (218D689C), live via poke (no kernel build), owner eyeball: (A) DS_TOP 0x0ae61000 op=3 (DS0|DS1) + QS 540x2340->540x2340 bilinear (QS_OP_MODE 0x61030001; bit 31 not writable): picture normal, flush latched 6 ms. (B) LM0/LM1 OUT_SIZE 562x2436 (0x09840232), DMA0 OUT_XY (22,48), DS0/DS1 steps H 0x214dc0 V 0x215015, preload 0x03040304, SRC 562x2436 DST 540x2340, flush 0x208c0: owner saw picture shrunk ~4% centred with thin black border, no seam, still updating; latched 2 ms, INTF1 frames at 90 Hz. So the LM-output dest scalers DOWNSCALE a dual-LM canvas with one DMA pipe in source split (right-mixer offset follows LM width) and both VIGs untouched. Restored exact originals (readback = pre-test dump), klog over test: dropped 0, ubwc err 0, no faults; post-restore layers dma0 1080x2340 1:1. Not yet tested: odd 1125 split (563/562 + DS1 init phase), 2-layer DMA0+DMA1 frames under DS, colour bit 14 (8-bit flag) correctness, touch, soak. Design note: simplest route = present 1125x2436 as both canvas and display size again (iPhone X identity, CA renders 1125x2436 with no intermediate pass, no UIKit plist) and scale invisibly in the kernel with DS0/DS1 instead of VIG0/VIG1; telling CA lcd 1080x2340 + canvas 1125x2436 would make CA add a GPU intermediate pass unless IOMFBScalingLimits is published.
- 2026-12-05 18:17 DSP-04/claude [rdsp04b (C2A1817F)]: Kernel path built and verified on rdsp04b (kern.uuid C2A1817F, task/DSP-04 3e9c7ed6, sweetfbx=263 = 1125x2436 presented, 458 ppi). rdsp04a (same kernel) reset once to fastboot ~60 s after fastboot boot with NO netlog at all (died before USB net, i.e. before any scanout code ran); identical rebuild rdsp04b booted fine: logged as a one-off early reset, cause unknown. Live during animation: DS_TOP 3, DS steps H 0x215555 V 0x215015, DS 563x2436->540x2340, LM0/LM1 563x2436, DMA0 1125x2436 1:1 at 0,0, CTL0 DMA0 on both LMs, VIG0/VIG1 QS op 0 (free). 1-layer frames on DMA0, 2-layer Photos frames on DMA0+DMA1 (367, fail 0). Touch: tap at the pre-DSP-02 Calendar position (916,573) opened Calendar; uncompressed canvas shot = pre-DSP-02 375 pt layout, status bar normal (logs/shots/dsp04b-canvas.png, dsp04b-after-tap.png). HM_GATE_FLAG_SURF must be 1125x2436 in this mode (temp override; flag display 100%). fpsbench (main script) r2-r4 valid (r1 invalid: pages phase 0 fps after backboardd restart): GPU ms/fr 4.95/5.11/5.18, busy 18.5/18.0/18.3%, bbd CPU 32.8/32.9/33.1%, SB 12.0/11.6/11.5%, fps all 37.5/35.2/35.3, dropped 0. vs native DSP-02 (4.34-4.87 ms, bbd 30.5-35.0) and pre-DSP-02 VIG scaling gpu14-warm (5.23-5.35 ms, bbd 37.4-38.1). Stability 36 min: 0 panic, 0 SpringBoard/backboardd crash, 0 MDP not-latched, 0 UBWC err (assistantd loop as on rdsp02d). Wi-Fi OK (SSH over Wi-Fi). NOT merged: status bar shows no cellular indicator (earlier 375 pt boots showed SOS; CommCenter up and reading the modem) - unexplained, needs a check; owner eyeball of the centre seam (DS1 input starts 0.5 canvas px right of the ideal split) still pending. Also on branch: fpsbench reads the pipe CTL0 stages (8b29f9c0). Next: owner look + cellular check, then merge with [boot] rdsp04b, HM_GATE_FLAG_SURF=1125x2436, device.conf display line.
- 2026-12-05 19:43 DSP-04/agent [rdsp04b (C2A1817F)]: Merged to main (4d1b9652): task/DSP-04 3e9c7ed6 (kernel DS0/DS1 mode) + 8b29f9c0 (fpsbench pipe-aware shots) + a730f8b2 ([boot] = rdsp04b kern.uuid C2A1817F, cmdline rdsp04b sweetfbx=263; HM_GATE_FLAG_SURF=1125x2436 promoted; device.conf display line + docs-gen). Owner eyeballed rdsp04b: no centre seam, no scaling artefacts. Cellular status-bar item missing is pre-existing (same on rdsp02d: SB cellularRadioCapabilityEnabled=NO while CommCenter is registered; owner confirms long-standing), not a DSP-04 regression -> learnings/cellular. Phone stays on rdsp04b = manifest; state diff: no boot drift. Boot slot still rstr07c (owner flash only). Follow-ups: hmetal should derive the display surface size (drop HM_GATE_FLAG_SURF), DS1 half-pixel phase, IOMFBScalingLimits for YUV, DMA2 third layer, GPU-07 M2Scaler via VIG1->LM2->CTL1->WB2, pa shot for DS/LM width, DSP-03 rewrite (no SpringBoard swizzle).
