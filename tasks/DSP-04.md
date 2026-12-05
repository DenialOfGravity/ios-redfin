# DSP-04: Destination scalers (DS0/DS1) for a 375 pt canvas with both VIG pipes free

| | |
|---|---|
| State | todo |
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
