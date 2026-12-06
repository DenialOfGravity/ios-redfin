# DSP-05: DSP-04 follow-ups: scaler features, DMA2, M2Scaler, tooling, status bar

| | |
|---|---|
| State | done |
| Owner | DSP-05/gemini |
| Branch | `task/DSP-05` (worktree `~/wt/DSP-05`) |
| Priority | - |
| Value / complexity | 4/5 / 4/5 (per item below; take them one at a time) |
| Phone use | heavy (RAM boots, fpsbench, poke reads/writes of MDP registers) |
| Owner needed | yes: eyeball checks for items 2, 3, 4 and 7; item 5 needs a video/JPEG test pass |
| Depends on | DSP-04 (merged 4d1b9652, baseline rdsp04b, kern.uuid C2A1817F) |
| Related | DSP-02, DSP-03, DSP-04, GPU-07, GPU-12, TEL-02, TEL-11, TEL-12; `pa learnings display`, `pa learnings cellular`, `pa learnings tooling` |
| Kernel changes | commits on `task/DSP-05` in `xnu/src` (mainly `xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp`) |

## Problem

Since DSP-04 the panel runs a 375 pt 1125x2436 canvas. The canvas is scanned out 1:1 on DMA0/DMA1 (Source Split), and the
LM-output destination scalers DS0/DS1 scale it to 1080x2340. VIG0/VIG1 (the only scaler + CSC pipes on SM7250) are now
idle. That opens up features DSP-01/02 had to rule out. The DSP-02/04 audit also left loose ends. Each item below is
separate: do them one at a time, each with its own commits, A/B and checkpoint, and split one into its own task when it
grows.

Pipe budget to aim for (SM7250 lito: VIG0, VIG1, DMA0-2; 4 LMs, 4 CTLs, WB2, CDM):
- DMA0-2: UI layers 1:1 (up to 3).
- VIG0: display layers that need scaling or YUV->RGB (video, scaled layers QuartzCore hands over).
- VIG1: memory-to-memory scaler for AppleM2ScalerCSCDriver (GPU-07) via LM2 -> CTL1 -> WB2.
- DS0/DS1: canvas -> panel scaling (already in use since DSP-04, independent of the SSPPs).

### 1. HakiosMetal should take the display surface size from the system, not from env

`phone/hmetal/redfin/native_adreno_transport.cpp:98`: `displaySurfaceSize` defaults to 1125x2436 unless
`HM_GATE_FLAG_SURF` / `HM_FLUSH_AFTER_SURF` is set. Under DSP-02 it had to be 1080x2340, under DSP-04 1125x2436 (manifest
`/var/local/hmetal/env`). With the wrong value the flag display gate silently stops matching (flag display 0 % instead of
100 %). Read the presented size instead (IOMobileFramebufferGetDisplaySize / canvas, or a `kern.sweet_*` sysctl the kernel
already knows: `fLogicalW/H`), keep the env var only as an override, then drop it from the manifest.

### 2. DS1 half-pixel phase at the centre split

The 1125-wide canvas is split 563 | 562 (LM width `sweet_mdp_lm_half` = 563, one padding column). DS1's input
starts at canvas x = 563, but the exact split for 1080/2 output columns is 562.5. The QSEED init phase can't go negative.
The owner saw no seam on rdsp04b (2026-12-05), so this is cosmetic. Options: put the extra column on LM0's right edge
instead and give DS1 a +0.5 px init phase, or let the LMs overlap by one column. Check with a 1-px vertical line test
pattern at x = 562/563 before and after.

### 3. Publish IOMFBScalingLimits so iOS hands scaled / YUV layers to the display

QuartzCore reads `IOMFBScalingLimits` (RGBLayer_MinScaleFraction, RGBLayer_MaxScale, YUVLayer_MinScaleFraction,
YUVLayer_MaxScale) from AppleCLCD. Our kernel never publishes it, so every scaled layer and every video frame is composited
by the GPU first. With VIG0 free: publish limits that match QSEED3LITE (max scaled linewidth 2560, downscale limits from
`lito-sde.dtsi`), and add a VIG0 layer path in `sweet_mdp` for scaled RGB and NV12 (CSC) layers next to the DMA path.
Measure GPU ms/frame and backboardd CPU on video playback (TV app, VLC) and Photos zoom, before and after.

### 4. DMA2 as a third 1:1 UI layer

Direct scanout takes up to 2 layers today (DMA0+DMA1; 367 two-layer Photos frames, 0 failures on rdsp04b). DMA2
(0x29000, flush bit 1<<24) is unused. Add it as a third stage (look up its CTL layer-staging bits and smart-DMA rect
rules in the SDE driver first) and see how many frames move from GPU composition to direct scanout in Control Center,
Photos and app switching (fpsbench, bbd CPU, GPU busy).

### 5. Reopen GPU-07 (AppleM2ScalerCSCDriver) on VIG1 + writeback

GPU-07/GPU-12 deferred M2Scaler: option A (Adreno single ring) was blocked by ring contention, option B because both VIGs
were busy with display. DSP-04 frees VIG1, and SM7250 has a writeback block WB2 (0x66000, linewidth 4096) plus CDM
(0x7a200) for RGB->YUV. VIG source width 4096 allows a 4K downscale. Path: VIG1 -> LM2 -> CTL1 -> WB2 (+CDM), run
on its own CTL so it doesn't touch the panel CTL0. The remaining blocker from GPU-12: VideoToolbox and AppleJPEG fail
outright when a format/scale is rejected, so the driver must cover their full format matrix (list it from the
IOSurfaceAccelerator ABI audit in GPU-12) before it is exposed. Start with a proof that VIG1 -> WB2 writes a correct
scaled NV12/BGRA buffer via poke, then the IOKit driver.

### 6. Screenshot tooling for the DMA/DS pipeline

- `pa shot` composes only the LM0 width (563 of 1125 columns under DSP-04) and reads VIG0, which keeps a stale
  bootloader buffer since DSP-02. Make it follow CTL0's staging (DMA0/DMA1/DMA2/VIG) and the full source width
  (`tools/agent/fb-shot.py` `where()`, `tools/agent/mdp-layers.py`). fpsbench was fixed in 8b29f9c0, so reuse that logic.
- UBWC scanout can't be read at all (learnings/tooling L5, L6). Today's workaround: `kern.sweet_ubwc_disp 0` --temp,
  restart backboardd, read DMA0 SRC0 via `/dev/pmem`, then revert. A host-side UBWC decoder would remove the restart.
- Remove the leftover 1125x2436 / 1080x2340 hard-codes in tools that assume one mode (`ctx grep "1125|2436|1080x2340"
  --path "tools/**"`).

### 7. DSP-03 is superseded at 375 pt: verify and close (or rewrite)

DSP-03 is about the Control Center grid hitting the < 375 pt layout bucket at 360 pt (native DSP-02). At 375 pt (DSP-04)
that bucket no longer applies. Its proposed fix (a SpringBoard `DYLD_INSERT_LIBRARIES` swizzle) also breaks the AGENTS.md
rule "never patch iOS apps or Apple binaries". Check Control Center on rdsp04b (margins symmetric, owner eyeball) and set
DSP-03 to done as superseded. If 360 pt native ever returns, the fix has to come from what the system reports (screen
size/scale), not a swizzle.

Related clean-up: `/var/mobile/Library/Preferences/com.apple.UIKit.plist` still sets
`UIStatusBarVisualProviderClassName=_UIStatusBarVisualProvider_Split1125` from DSP-02 (outside the manifest roots; original
at `.dsp02-orig`). It is a no-op at 1125x2436, but it should go back to the original or be recorded in the manifest.

### 8. Status bar has no cellular item (pre-existing, belongs in TEL)

Not a display bug (learnings/cellular, 2026-12-05). CommCenter gets SIM Ready and registers on LTE about 60 s after boot, but
SpringBoard's `STTelephonyStatusDomainData` keeps `cellularRadioCapabilityEnabled = NO` and "No Service / Searching"
(sometimes "Emergency Only" -> the SOS glyph). With capability NO the notch status bar drops the cellular item. Same on
rdsp02d. The owner says it has been like this since cellular moved into the kernel (TEL-12). TEL-02 once had bars via
`1440-redfin-dt-baseband.patch` (still in the tree). Find what feeds `cellularRadioCapabilityEnabled` (CoreTelephony radio
capability -> SystemStatus) and why it's NO now. Split this into a TEL task before working on it. The 5-minute
CommCenter data-connection reset loop is TEL-11.

### 9. Watch for: rdsp04a early reset

The first boot of the DSP-04 kernel reset to fastboot ~60 s in, with no netlog (before USB networking, so before
any scanout code); the identical rebuild rdsp04b booted fine. If a boot of this kernel resets early again, save it with
`pa crashdump --twrp` before booting anything else, and record it here.

## Goal

Use the freed VIG pipes for real iOS features (display scaling/YUV layers, M2Scaler). Get a third direct-scanout
layer. Make the tooling and HakiosMetal follow the display mode on their own. Close DSP-03.

## Steps

1. Item 1 (HakiosMetal surface size): userland only, smallest; A/B flag display % with the env var removed.
2. Item 6 (pa shot): needed to check everything else.
3. Item 7 (DSP-03 check + UIKit plist).
4. Item 4 (DMA2), then item 3 (IOMFBScalingLimits + VIG0 layer path); fpsbench before/after each.
5. Item 5 (M2Scaler): proof of VIG1 -> WB2 via poke first; stop and report before writing the IOKit driver.
6. Item 2 (DS1 phase) when convenient.
7. Item 8: split into a TEL task.

## Done when

- HakiosMetal works in both 360 pt and 375 pt modes without `HM_GATE_FLAG_SURF`.
- pa shot returns the full canvas under DMA/DS scanout.
- DMA2 is used for 3-layer frames (0 failures over a 10-min smoke test).
- IOMFBScalingLimits is published, and video/scaled layers go to VIG0 with a measured GPU/CPU saving.
- M2Scaler has a GO/NO-GO with evidence (driver merged, or its own task with the format matrix).
- DSP-03 is closed; item 8 is filed as a TEL task.
- Each merged item passes the 10-min smoke test (display/touch, Wi-Fi, cellular as on the baseline).

## Stop and report if

- A write to DS/VIG1/WB2/CTL1 registers hangs the display or resets the phone: restore with the saved register values,
  record the exact write, don't retry blindly.
- Reading an MDP address outside the known blocks: don't (unknown /dev/pmem reads reset the phone).
- VIG0 layers show colour or tearing problems on any core app (Settings, Safari, Photos, Camera, TV).
- M2Scaler would need any Apple binary patched or a fallback that VideoToolbox doesn't have.

## Result log
- 2026-12-05 19:49 DSP-05/gemini [rdsp04b (C2A1817F)]: starting:
- 2026-12-05 20:10 DSP-05/gemini [rdsp04b (C2A1817F)]: items 1, 6, 7, 8 done: (1) HakiosMetal d285922f13 reads IOMobileFramebuffer/disp0 canvas-width/height, HM_GATE_FLAG_SURF dropped from manifest, verified 748/748 (100%) flag display 0 unflagged 0 cs_invalid_page on rdsp04b (host 412+17+216 A635/A620); (6) mdp-layers.py/fb-shot.py/pa/prof/*.py fixed for DMA/DS full 1125x2436 width & dynamic geometry (8f48917b), verified live linear shots; (7) Control Center symmetric at 375pt (dsp05-cc-375pt-1205-200259.png), DSP-03 closed as superseded, UIKit.plist restored to .dsp02-orig; (8) split cellular status bar bug to TEL-13. Next: item 4 (DMA2 3rd 1:1 layer) + item 3 (IOMFBScalingLimits + VIG0 scaled/YUV).
- 2026-12-05 21:23 DSP-05/gemini [rdsp05d (60B407F9)]: Items 2-5 hw-proven on rdsp05b/c/d: DMA2 3rd layer (458 UBWC frames, 0 err; IOMFBDisplay 1-detached-layer cap noted), IOMFBScalingLimits + VIG0 scaled RGB (22 live Photos frames, 0 fail) + NV12 CSC_10BIT/QSEED3LITE verified pixel-exact, M2Scaler WB2+CDM0 GO (T1 BGRA 64->32, T2 NV12->BGRA, T3 BGRA->NV12 CDM all exact, ~0.27ms HW, CTL0 untouched; stopping before IOKit driver per Step 5), DS1 +0.5px phase toggle verified (LM0 562 / LM1 563 / DS1 init 0x100000). Next: fpsbench + smoke.
- 2026-12-05 21:33 DSP-05/gemini [rdsp05d (60B407F9)]: 10-min smoke + 3x fpsbench complete on rdsp05d (kern.uuid 60B407F9, up 11+ min, 7581 frames, 0 fail, 0 UBWC err, 100% flag display 7589/7589). fpsbench vs dsp04-ds: pages on-time 77.8->82.9% (GPU p95 15.1->10.2ms), open 74.8->90.3%, close 85.6->92.1% (GPU p50 9.9->5.3ms), close2 75.4->89.0% (GPU p50 9.8->5.1ms), open2 36.6->45.8% (GPU p50 17.0->13.2ms). All 7 commits clean on task/DSP-05 (b768c290); rdsp05d left running for owner eyeball checks (items 2,3,4,7) and M2Scaler IOKit driver GO decision (item 5).
- 2026-12-05 22:03 DSP-05/gemini [rdsp05d (60B407F9)]: Merged to main (9a88fa10) and baselined to rdsp05d (kern.uuid 60B407F9, kernel b768c290ec). Owner eyeball checks passed (Control Center, Photos zoom, app open/close, no visible centre split). Item 1 (HakiosMetal dynamic canvas size, HM_GATE_FLAG_SURF dropped, 100% flag display 7589/7589), Item 2 (DS1 +0.5px toggle verified), Item 3 (IOMFBScalingLimits + VIG0 RGB/NV12: fpsbench open 74.8->90.3%, close GPU p50 9.9->5.3ms, pages GPU p95 15.1->10.2ms), Item 4 (DMA2 3rd layer hw-proven, 458 UBWC frames 0 err), Item 5 (M2Scaler WB2+CDM0 GO, split to DSP-06), Item 6 (pa shot / mdp-layers / fb-shot / prof tools), Item 7 (DSP-03 closed, UIKit plist restored), Item 8 (split to TEL-13), Item 9 (rdsp05b early reset crashdumped).
