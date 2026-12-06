# DSP-07: DSP-02/04/05 audit fixes: VIG1 isolation, VIG0 NV12, DS0/1 edge cases, and DMA screenshot tooling

| | |
|---|---|
| State | done |
| Owner | DSP-07/antigravity |
| Branch | `task/DSP-07` (or fold Part A directly into `task/DSP-06`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (fixes live VIG0 NV12 bug, protects DSP-06 VIG1 ownership on sleep/fallback, restores tear-free DMA shots) / 2/5 |
| Phone use | medium (RAM boot to verify live VIG0 NV12 video + sleep/wake VIG1 isolation + Night Shift/True Tone + pmemsnap) |
| Owner needed | light (quick eyeball of live NV12 video colour + Night Shift/True Tone under DS0/DS1) |
| Depends on | DSP-05 (merged `9a88fa10`, `rdsp05d`); coordinates with active DSP-06 |
| Related | DSP-02, DSP-04, DSP-05, DSP-06, GPU-07; `pa learnings display`, `pa learnings tooling` |
| Kernel changes | `xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp`, `xnu/src/bsd/dev/sweet_gpu.c` |

## Problem

An audit of the DSP-01 → DSP-02 (1:1 native) → DSP-04/05 (DS0/DS1 scaling + DMA0–2 + VIG0 + WB2 proof) transitions found several real kernel bugs, a `VIG1` ownership hazard for `DSP-06`, and host/phone screenshot tools still hardcoded to `VIG0`.

## Scope

### Part A — Directly affects `DSP-06` (can be folded straight into `task/DSP-06`)

1. **Permanent `VIG1` isolation from `CTL0`:**
   - `sweet_scan_leave()` (`SweetFramebuffer.cpp:6173`) → `sweet_mdp_restore_locked()` reverts `CTL0` back to ABL's dual-VIG (`VIG0 + VIG1`) on every display sleep, non-slot fallback, and the first 2 wake frames (`slotRun < 3`).
   - While `CTL0` holds `VIG1`, background `AppleM2ScalerCSCDriver` transfers (screen-off Photos thumbnailing, AirDrop/iCloud export, video transcodes, Camera burst) will collide with `CTL0`.
   - Fix: either (a) scan the `1080x2340` panel buffer 1:1 on `DMA0` Source Split (with `DS0/DS1` off) during fallback/fade/sleep so `CTL0` never reclaims `VIG1` after boot, or (b) arbitrate `VIG1` cleanly under `sweet_mdp.lock` and wait/defer `M2Scaler` whenever `CTL0` stages `VIG1`.
2. **`p mdp wb` cleanup & safety (`SweetFramebuffer.cpp:4975-5121`):**
   - Save/restore full `VIG1` state (`SSPP_PE`, `QS_*`, `VIG_CSC_10` matrix/clamp/bias), invalidate `sweet_mdp.pipe_cfg[MDP_PIPE_VIG1].valid = false`, and guard against `CTL0` racing `VIG1` under `sweetmdpds=0` (note: `DSP-06` `rdsp06a1` already landed `WB2_DONE` completion and `DST_ALPHA_X=0xff` on `task/DSP-06`).
3. **Optional bonus unlocked by `DSP-06`: hardware UBWC screenshot hook via `VIG1 -> WB2`:**
   - `VIG1` decodes UBWC 3.0 in hardware and `WB2` writes linear BGRA in <1 ms without touching `CTL0` or restarting `backboardd` — solving `pa shot` and `redfin-fpsbench.sh` (`SHOTSRC=ubwc`) UBWC blindness (`docs/learnings/tooling.md` L3/L5) with no host-side software UBWC decoder needed.

### Part B — Kernel display/MDP bug fixes (`SweetFramebuffer.cpp`, `sweet_gpu.c`)

1. **Fix live `VIG0` NV12 `SSPP_OP_MODE` bug (`SweetFramebuffer.cpp:4516`) + live-test NV12 video:**
   - Line 4516 writes `(sweet_mdp.uold[ref][4] & ~1u) | (1u << 16)` to `SSPP_OP_MODE` (`+0x38`). On Qualcomm DPU/SDE, `SSPP_SRC_OP_MODE` bit 16 is **`IGC_EN`** (Input Gamma Correction with an unprogrammed LUT), not CSC. DPU 6.2 CSC_10BIT is controlled solely by `VIG_CSC_10_BASE` (`+0x1a00`), which is why `sweet_wb_run_once` (`:4866`) wrote `SSPP_OP_MODE = 0` and passed T2 pixel-exact.
   - Remove `| (1u << 16)`, live-test actual NV12 video on `VIG0` (`CTL0`) in TV/Safari/Photos/VLC, and select BT.601 vs BT.709 CSC coefficients from the `IOSurface` `YCbCrMatrix` property instead of hardcoding BT.709.
2. **NV12 fallback safety (`SweetFramebuffer.cpp:2835, 9086, 9437, 9520`):**
   - `publishScalingLimits(true)` advertises `YUVLayer_MinScaleFraction=4, YUVLayer_MaxScale=20`, but `presentCPU`, `presentGPU`, and `presentGPULayers` all reject non-BGRA (`420v`/`420f`), silently dropping frames whenever an NV12 layer misses direct scanout (first 2 frames on wake while `slotRun < 3`, 2nd scaled/YUV layer such as PiP, >3 layers, or `sweetiomfbprops=1` setting `MaxSrcRectWidth=4096` vs `sw > 2560`).
   - Clamp/override `MaxSrcRectWidth` to `2560` in `publishScalingLimits(true)` even if `IOMFBMaxSrcPixels` already exists, make `p scaling 0` clean up symmetrically, and handle or prevent NV12 drops on the non-direct fallback path.
3. **Guard `sweet_scan_corners()` against non-BGRA / NV12 surfaces (`SweetFramebuffer.cpp:8024`):**
   - Currently checks `s->ubwcLive` only; if `p scanout corners 1` is active on a 1-layer NV12 surface, `sweet_scan_corners` writes 4 B/px BGRA into a 1 B/px Y plane (memory corruption). Guard on `s->pixelFormat == SWEET_FB_FORMAT_BGRA && !sAux.ly[0].isYuv`.
4. **Fix `sweet_mdp_ds_phase` (`SweetFramebuffer.cpp:3960, 5215, 6071`):**
   - Update `sweet_mdp_lm_half` (`562` when `dsphase=1`, `563` when `0`) so `sweet_mdp_stage_layers` splits sub-rect layers at the true LM0/LM1 boundary.
   - Hold `fb->fLock` when flushing `CTL0` from `p mdp dsphase` (currently only holds `sweet_mdp.lock`, racing with the scanout thread).
   - Decide whether to default `dsphase=1` (or expose a boot-arg).
5. **Gate 3 px edge snapping on scaling (`SweetFramebuffer.cpp:6276-6289`):**
   - Only run the `<= 3 px` edge snap when `fw != lw || fh != lh` (pre-DSP-04 VIG panel scaling). In DS/native 1:1 canvas coordinates (`fw == lw && fh == lh`), it distorts genuine 1–3 px insets and breaks `sw == dw`, kicking 1:1 DMA layers onto `VIG0`.
6. **Fix `sweet_mdp_ds_check()` failure fallback (`SweetFramebuffer.cpp:4057-4064`):**
   - Clear `sweet_mdp_layers &= ~8u` if `sweet_mdp_ds_check` fails and drops `sweet_mdp_ds_mode` to `0`; otherwise `sweet_scan_swap` stays in the DMA allocator (`maxVig = MDP_PIPE_VIG0`) and fails every 2-layer scaled frame with `"no pipe"` instead of falling back to `VIG0+VIG1`.
7. **Diagnostic pokes & stale metadata:**
   - Update `p mdp ssplit` (`SweetFramebuffer.cpp:4607`) and `p mdp dma`/`dmalin` (`:4686`) so they don't double-downscale when `sweet_mdp_ds_mode == 1`.
   - Dump `DS_TOP`/`DS0`/`DS1` and `CTL_LAYER_EXT2` in `p mdp dump` (`SweetFramebuffer.cpp:3382`).
   - Remove stale `6=force DMA2` comment (`SweetFramebuffer.cpp:2445`) and update `kern.sweet_mdp_layers` sysctl description (`xnu/src/bsd/dev/sweet_gpu.c:2466`) to document bits 3–5.

### Part C — Tooling & phone-side verification/cleanup

1. **`pmemsnap` + `pa shot` DMA support:** teach `phone/tools/pmemsnap.c` to accept an SSPP register base (or read `CTL0` `0x0ae02000`) and invoke it for `dma0–2` in `tools/agent/pa:636` so active linear screenshots regain black-line mending.
2. **Fix remaining hardcoded `VIG0` (`0x0ae05000`) scripts:** update `tools/agent/pa-session.sh:241` and `tools/agent/bench/p4-shot.sh:6` to read the `CTL0`-staged pipe.
3. **Fix `tools/agent/pa:619` dual-VIG check & `mdp-layers.py` docstring:** match ABL dual-VIG (`VIG0` on LM0-only + `VIG1` on LM1-only) so `sweetmdpds=0` 2-layer Source Split doesn't burn 12 retries; update stale docstring in `tools/agent/mdp-layers.py:10-13`.
4. **Phone-side checks:**
   - Verify `/var/mobile/Library/Preferences/com.apple.UIKit.plist.dsp02-orig` is removed on the phone (outside `state/redfin.toml` managed roots).
   - Eyeball-check Night Shift / True Tone (`kern.sweet_cm=1`, DSPP0/1 PCC) under `DS0/DS1`.
   - Watch for any recurrence of the ~61 s early reset to fastboot (`rdsp04a`, `rdsp05b`; zero netlog) and capture `pa crashdump --twrp` / pstore if it happens again.

### Part D — Unlocked future opportunities (split out when ready, not required to close DSP-07)

- Zero-CPU hardware rounded corners (or `sweethud` overlay) on UBWC surfaces using idle `DMA2` (or `smart_dma` multirect, now unblocked by 1:1 canvas mixing).
- 10-bit P010 (`x420`/`xf20`) HDR video display scanout on `VIG0` (10-bit end-to-end through `LM -> DSPP -> DS -> PP`).
- Dynamic logical canvas / iOS Display Zoom (`375 pt` / `360 pt` / `390 pt`) via `DS0/DS1`.

## Goal

Close every bug, edge case, and tooling regression identified in the DSP-01..05 audit, ensure `CTL0` never clashes with `DSP-06`'s `VIG1` ownership, and verify live `VIG0` NV12 playback + Night Shift/True Tone under `DS0/DS1`.

## Done when

- `VIG1` is safe from `CTL0` collision across sleep/wake/fallback (either via `DMA0` panel-buffer path or `sweet_mdp.lock` arbitration).
- Live `VIG0` NV12 playback (`SSPP_OP_MODE` bit 16 removed + BT.601/709 matrix) is verified visually on `CTL0` with zero fallback drops or corner memory corruption.
- `dsphase` (`lm_half` + `fLock`), 3 px snap gating, `ds_check` fallback, `p mdp dump/ssplit/dma/wb`, and stale comments/sysctl text are fixed.
- `pmemsnap`, `pa shot`, `pa-session.sh`, and `p4-shot.sh` work cleanly on `DMA0–2`; `.dsp02-orig` absence and Night Shift/True Tone under `DS0/DS1` are confirmed on phone.
- 10-min smoke test passes and changes are merged to `main`.

## Stop and report if

- Switching fallback/sleep off ABL dual-VIG onto `DMA0` causes any sleep/wake blanking or fade regression (keep `sweet_mdp.lock` arbitration as the safe fallback).
- Live NV12 playback on `VIG0` triggers SMMU faults, colour inversion, or dropped frames.

## Result log
- 2026-12-05 22:38 audit/gemini: Created from post-DSP-05 audit; Part A items directly coordinate with active DSP-06 (and can be folded into task/DSP-06).
- 2026-12-06 00:42 DSP-06/gemini [rdsp06h (C2481E92)]: Folded into DSP-06 merge to main: Part A.1 (permanent VIG1 isolation via restore-dma0 + sweet_gpu_panel_dma), Part A.2 (p mdp wb VIG1 lock/restore/WB2_DONE/DST_ALPHA_X), Part B.1 code fix (removed bogus SSPP_OP_MODE IGC_EN bit 16), Part B.3 (sweet_scan_corners NV12 guard), Part B.4 (dsphase lm_half + fLock), Part B.5 (3 px snap gated on scaling), Part B.6 (clear sweet_mdp_layers bit 3 on ds_check failure). Remaining on DSP-07: Part A.3 (optional UBWC WB2 shot hook), Part B.1 remainder (live VIG0 NV12 verification + BT.601/709 YCbCrMatrix), Part B.2 (NV12 fallback safety + MaxSrcRectWidth=2560), Part B.4 default decision, Part B.7 (diagnostic pokes/metadata), and all of Part C (pmemsnap/pa shot DMA, pa-session/p4-shot, dual-VIG check, UIKit.plist.dsp02-orig + Night Shift eyeball).
- 2026-12-06 14:05 DSP-07/antigravity [rtr-0007 (3B9F4BAA)]: Remaining DSP-07 items implemented & verified on task/DSP-07 (HEAD 54e2915c, rtr-0007 kern.uuid 3B9F4BAA): B.1 SweetSurface sel 0x1b/create YCbCrMatrix + VIG0 BT.601/709 CSC verified live (vig_yuv=12, SSPP_OP_MODE=0x80000000 bit16=0, CSC10 dynamic BT.601 02540331/1e601f37/04090254 -> BT.709 02540395/1eef1f92/04390254, 0 SMMU faults); B.2 MaxSrcRectWidth=2560 always clamped, p scaling 0 symmetric cleanup, presentGPU/presentGPULayers/presentCPU NV12 fallback verified (letterboxed 1280x720 '420v' drawn -> BGRA R/G/B/W exact, 0 drops); B.4 dsphase=0 kept & dsphase=1 refused (asymmetric LM0=562|LM1=563 wedges SM7250 CTL0); B.7 p mdp dump (DS_TOP/DS0/DS1/EXT2) & dmalin(ds 0)/ssplit(ds 1) verified no double-downscale + sysctl desc/comment cleanup; Part C pmemsnap DMA0-2/auto built+tested, pa shot dual-VIG/DMA + pa-session/p4-shot/mdp-layers updated, UIKit.plist.dsp02-orig removed, Night Shift/True Tone (DSPP0/1 PCC en 1/1) verified under DS0/DS1. Part A.3 (HW UBWC WB2 shot) deferred cleanly (crosses SweetM2Scaler boundary + needs ~11MB WB2 scratch + VIG1 UBWC proof). Ready for coordinator integration + owner eyeball of live video color & Night Shift.
- 2026-12-06 15:46 DSP-07/antigravity [rtr-0007 (3B9F4BAA)]: merged: e3fb5cec (task/DSP-07 54e2915c) into main, promoted rtr-0007 (3B9F4BAA, task_DSP-07-54e2915c9d) in state/redfin.toml (4a712c5e); VIG0 BT.601/709 YCbCrMatrix + MaxSrcRectWidth=2560 + NV12 fallback conversion + symmetric dsphase=0 guard + DMA pmemsnap/pa shot verified live; owner accepted merge while away from phone, hands-on eyeball tracked in RES-02
