# DSP-04: Destination scalers (DS0/DS1) for a 375 pt canvas with both VIG pipes free

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/DSP-04` (worktree `~/wt/DSP-04`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Kernel changes | commits on `task/DSP-04` in `xnu/src` |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

## Stop and report if

## Result log
- 2026-12-05 16:51 DSP-04/claude [rdsp02d (218D689C)]: Read-only probe on rdsp02d (218D689C) via /dev/pmem, screen on, no faults after: MDP dest-scaler top 0x0ae61000 HW_VERSION(+0x10)=0x10000000, OP_MODE(+0x00)=0 (DS0/DS1 off, unused by ABL). DS0 0x0ae61800 and DS1 0x0ae62000 each hold a QSEED block identical in layout to VIG0+0xa00: version 0x3000 (QSEED3LITE, same as VIG), reset defaults (steps 0x200000, enable bit clear, +0x04=0x61000000). So: present, clocked, readable, same scaler type our kernel already programs on VIG. Not yet shown: that DS downscale works on the LM output path (needs a write test: DS_TOP op-mode + per-LM QS steps 563->540 / 2436->2340 with LM width = canvas half). Dumps: logs/ds-probe-1205/. Next: owner go for the write test (p mdp take/restore, display may blank until restore).
- 2026-12-05 17:00 DSP-04/claude [rdsp02d (218D689C)]: Write test PASSED on rdsp02d (218D689C), live via poke (no kernel build), owner eyeball: (A) DS_TOP 0x0ae61000 op=3 (DS0|DS1) + QS 540x2340->540x2340 bilinear (QS_OP_MODE 0x61030001; bit 31 not writable): picture normal, flush latched 6 ms. (B) LM0/LM1 OUT_SIZE 562x2436 (0x09840232), DMA0 OUT_XY (22,48), DS0/DS1 steps H 0x214dc0 V 0x215015, preload 0x03040304, SRC 562x2436 DST 540x2340, flush 0x208c0: owner saw picture shrunk ~4% centred with thin black border, no seam, still updating; latched 2 ms, INTF1 frames at 90 Hz. So the LM-output dest scalers DOWNSCALE a dual-LM canvas with one DMA pipe in source split (right-mixer offset follows LM width) and both VIGs untouched. Restored exact originals (readback = pre-test dump), klog over test: dropped 0, ubwc err 0, no faults; post-restore layers dma0 1080x2340 1:1. Not yet tested: odd 1125 split (563/562 + DS1 init phase), 2-layer DMA0+DMA1 frames under DS, colour bit 14 (8-bit flag) correctness, touch, soak. Design note: simplest route = present 1125x2436 as both canvas and display size again (iPhone X identity, CA renders 1125x2436 with no intermediate pass, no UIKit plist) and scale invisibly in the kernel with DS0/DS1 instead of VIG0/VIG1; telling CA lcd 1080x2340 + canvas 1125x2436 would make CA add a GPU intermediate pass unless IOMFBScalingLimits is published.
- 2026-12-05 18:17 DSP-04/claude [rdsp04b (C2A1817F)]: Kernel path built and verified on rdsp04b (kern.uuid C2A1817F, task/DSP-04 3e9c7ed6, sweetfbx=263 = 1125x2436 presented, 458 ppi). rdsp04a (same kernel) reset once to fastboot ~60 s after fastboot boot with NO netlog at all (died before USB net, i.e. before any scanout code ran); identical rebuild rdsp04b booted fine: logged as a one-off early reset, cause unknown. Live during animation: DS_TOP 3, DS steps H 0x215555 V 0x215015, DS 563x2436->540x2340, LM0/LM1 563x2436, DMA0 1125x2436 1:1 at 0,0, CTL0 DMA0 on both LMs, VIG0/VIG1 QS op 0 (free). 1-layer frames on DMA0, 2-layer Photos frames on DMA0+DMA1 (367, fail 0). Touch: tap at the pre-DSP-02 Calendar position (916,573) opened Calendar; uncompressed canvas shot = pre-DSP-02 375 pt layout, status bar normal (logs/shots/dsp04b-canvas.png, dsp04b-after-tap.png). HM_GATE_FLAG_SURF must be 1125x2436 in this mode (temp override; flag display 100%). fpsbench (main script) r2-r4 valid (r1 invalid: pages phase 0 fps after backboardd restart): GPU ms/fr 4.95/5.11/5.18, busy 18.5/18.0/18.3%, bbd CPU 32.8/32.9/33.1%, SB 12.0/11.6/11.5%, fps all 37.5/35.2/35.3, dropped 0. vs native DSP-02 (4.34-4.87 ms, bbd 30.5-35.0) and pre-DSP-02 VIG scaling gpu14-warm (5.23-5.35 ms, bbd 37.4-38.1). Stability 36 min: 0 panic, 0 SpringBoard/backboardd crash, 0 MDP not-latched, 0 UBWC err (assistantd loop as on rdsp02d). Wi-Fi OK (SSH over Wi-Fi). NOT merged: status bar shows no cellular indicator (earlier 375 pt boots showed SOS; CommCenter up and reading the modem) - unexplained, needs a check; owner eyeball of the centre seam (DS1 input starts 0.5 canvas px right of the ideal split) still pending. Also on branch: fpsbench reads the pipe CTL0 stages (8b29f9c0). Next: owner look + cellular check, then merge with [boot] rdsp04b, HM_GATE_FLAG_SURF=1125x2436, device.conf display line.
- 2026-12-05 19:43 DSP-04/agent [rdsp04b (C2A1817F)]: Merged to main (4d1b9652): task/DSP-04 3e9c7ed6 (kernel DS0/DS1 mode) + 8b29f9c0 (fpsbench pipe-aware shots) + a730f8b2 ([boot] = rdsp04b kern.uuid C2A1817F, cmdline rdsp04b sweetfbx=263; HM_GATE_FLAG_SURF=1125x2436 promoted; device.conf display line + docs-gen). Owner eyeballed rdsp04b: no centre seam, no scaling artefacts. Cellular status-bar item missing is pre-existing (same on rdsp02d: SB cellularRadioCapabilityEnabled=NO while CommCenter is registered; owner confirms long-standing), not a DSP-04 regression -> learnings/cellular. Phone stays on rdsp04b = manifest; state diff: no boot drift. Boot slot still rstr07c (owner flash only). Follow-ups: hmetal should derive the display surface size (drop HM_GATE_FLAG_SURF), DS1 half-pixel phase, IOMFBScalingLimits for YUV, DMA2 third layer, GPU-07 M2Scaler via VIG1->LM2->CTL1->WB2, pa shot for DS/LM width, DSP-03 rewrite (no SpringBoard swizzle).
