# DSP-02: Native 1080×2340 (iPhone mini) display resolution — 1:1 DMA scanout & freeing VIG scaler pipes

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/DSP-02` (merged `90e2022b`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (frees VIG0/VIG1 scaler pipes via 1:1 DMA scanout, -7.8% GPU pixels/frame, sharper native 1:1 text) / 3/5 |
| Phone use | medium–heavy (RAM boot with `sweetfb_native=1`, UIKit/SpringBoard/MDP DMA verification, v4 fpsbench A/B) |
| Owner needed | optional (eyeball check of status bar, notch/corner layout, and app UI scaling at 360×780 pt) |
| Depends on | DSP-01 (done: Source Split + MDP SMMU bank-2 stage-1) |
| Related | DSP-01, GPU-07, GPU-01, GPU-03 |
| Kernel changes | yes (RAM-boot tested on `task/DSP-02`: `SweetFramebuffer.cpp` 1080×2340 native / DMA 1:1 scanout, `SweetHID.cpp` touch coordinates, optional `SweetSurface` slot sizes) |

## Motivation

Today `SweetFramebuffer` (`AppleCLCD`) advertises the iPhone X logical resolution (**1125×2436**, `375×812 pt @3x`) and uses SM7250's **QSEED3LITE** scalers (`VIG0`, and `VIG1` for 2-layer swaps under `DSP-01`) to downscale every display layer to the Pixel 5's physical **1080×2340** OLED panel. Because SM7250 only has 2 `VIG` pipes (`VIG0`/`VIG1`) and 3 non-scaling `DMA` pipes (`DMA0–DMA2`), scaling every layer consumes both `VIG` pipes during 2-layer media/Photos/Camera swaps (blocking `VIG1` reuse in `GPU-07` and limiting multi-layer scanout).

If iOS renders directly at the panel's native **1080×2340** (`360×780 pt @3x` — the iPhone 12 mini / 13 mini physical resolution):
1. **Free scaler pipes (`VIG0` + `VIG1`):** Unscaled 1:1 RGB/BGRA UI layers (`1080×2340 → 1080×2340`) can be scanned out on **`DMA0–DMA2`** (3 non-scaling DMA pipes, or up to 6 planes with `smart_dma` multirect), leaving **`VIG0`/`VIG1` free** for YUV video underlays, scaled layers, or writeback (`WB2` / `GPU-07`).
2. **7.8% fewer GPU pixels every frame:** `1080×2340` (`2.527 Mpx`) vs `1125×2436` (`2.741 Mpx`), reducing fragment/fill/bandwidth cost across `backboardd`, `SpringBoard`, and every app.
3. **1:1 pixel sharpness:** Eliminates the `1125→1080` horizontal / `2436→2340` vertical QSEED3LITE resampling blur on text and hairline UI.

## Prior Attempt & Why Retrying Now Is Much Cleaner

- **October 2026 (`r3`, `docs/history/redfin/port-plan.md:172-181`):** `r3` booted with `sweetfb_native=1` (from patch `0061`) before USB Ethernet, live logs, GPU, or `DSP-01` existed. `backboardd`/`SpringBoard` hung and the kernel log was overwritten before inspection.
- **What is different now:**
  - Live USB SSH, crash logs, kernel logs, and `pa` tooling make any `backboardd`/`SpringBoard`/UIKit failure immediately diagnosable.
  - `DSP-01` added **Source Split** and **MDP SMMU Bank-2 stage-1**, so `SweetFramebuffer` no longer depends on the `1125×2436` carve-out slot geometry alone and can scan out arbitrary `1080×2340` IOSurfaces directly on `DMA0–DMA2` (or `VIG0`/`VIG1` with scaler bypassed).

## Investigation & Implementation Plan

### Phase 1 — Desk Audit (no phone needed)
1. **Audit iOS 16.7.16 UIKit / SpringBoard / QuartzCore support for `1080×2340` (`360×780 pt @3x`):**
   - Check `UIKitCore` (`_UIStatusBarVisualProvider*`), `SpringBoard`, `FrontBoard`, and `MobileGestalt` in `apple-ref/16.7/dsc` for how iOS 16.7 handles `1080×2340 @3x` (`360×780 pt`) vs iPhone 12/13 mini (`ArtworkDeviceSubType` / `MainScreenWidth` / `MainScreenHeight` / `MainScreenScale` / `MainScreenPitch` / `DisplayCanvasSize`).
   - Verify whether iPhone X userland (`16.7.16`) has a valid status bar visual provider and safe-area insets for `360×780 @3x` (remember patch `0061` hit `rdar:45025538 "No status bar visual provider for screen"` on `360×800`, which is NOT an iPhone size, whereas `1080×2340` IS iPhone 12/13 mini's native panel size — check whether `16.7.16` expects `375×812` with `nativeScale=2.88` or supports true `360×780 @3x` directly).
2. **Audit hardcoded `1125×2436` assumptions in XNU & userland:**
   - `xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp`: `SWEET_FB_LOGICAL_W/H`, `sweetfb_native=1`, `SweetSurface` scanout carve-out matching (`s->width == SWEET_FB_LOGICAL_W`), `MaxSrcRectTotal`, corner mask geometry, GPU present fallback, and `DSP-01` Source Split pipe allocation.
   - `xnu/src/iokit/Kernel/arm/hid/SweetHID.cpp`: touch coordinate mapping under `sweetfb_native=1`.
   - `tools/agent/redfin-fpsbench.sh` / scripts: verify tap/swipe coordinates (`540,2335`, `914,290`, etc.) or parameterize if logical points change.

### Phase 2 — RAM-Boot Bring-Up & Root-Cause `sweetfb_native=1`
1. RAM-boot a test kernel with `sweetfb_native=1` (never flash) and capture live kernel + `backboardd`/`SpringBoard` crash/system logs to see the exact failure mode from `r3`.
2. Fix any `SweetFramebuffer` / `IOMFB` / `MobileGestalt` / `SweetHID` mismatches so `backboardd`, `SpringBoard`, status bar, Control Center, App Switcher, keyboard, Settings, Safari, Maps, Photos, and Camera all render and respond to touch cleanly at `1080×2340`.

### Phase 3 — 1:1 `DMA` Pipe Scanout & Benchmarks
1. Update `DSP-01`'s MDP pipe allocator in `SweetFramebuffer.cpp` so unscaled 1:1 RGB/BGRA layers (`src == dst`, `1080×2340` or 1:1 sub-rects) bind to **`DMA0`/`DMA1`/`DMA2`** via Source Split instead of `VIG0`/`VIG1`, keeping `VIG` pipes strictly for scaled/YUV layers (or free for future multi-layer / `WB2` use).
2. Verify visually (`pa shot` + eyeball check of status bar, corners, touch accuracy, 2-layer Photos/Camera/Video).
3. Run 3× `v4` `fpsbench` A/B (`1125×2436` vs native `1080×2340`) to measure the GPU frame time and on-time % win, plus full smoke test.

## Done when

- Either:
  - **Go:** Native `1080×2340` (`sweetfb_native=1` + any required `MobileGestalt`/`SweetFramebuffer`/`SweetHID` updates) boots cleanly with valid status bar, layout, and touch across core apps, unscaled display layers scan out on `DMA` pipes freeing `VIG0`/`VIG1`, `v4` `fpsbench` + smoke test pass, and changes are merged to local `main` (with `DSP-01`/`GPU-07` updated), **or**
  - **Clean stop:** Exact blocker in iOS 16.7.16 iPhone X userland (e.g. missing `360×780` UIKit provider or unfixable layout/notch mismatch) is documented with DSC/log proof so it isn't retried blindly again.

## Result log
- 2026-12-05 14:37 DSP-02/gemini [rdsp02a (F1B622C0)]: Stage 1 native 1080x2340 RAM-boot verified on rdsp02a (kern.uuid F1B622C0, task/DSP-02 @ 68b25961): stable >440s uptime, 0 panics, 0 SpringBoard/backboardd/app crashes, metal all on hm, 476 ppi, 1:1 sharp Home/Settings/Photos/Safari/CC/Camera, touch accurate (Settings->Wi-Fi tap hit). Two clear root-caused issues to fix in Stage 1b before DMA0-2: (1) kSweetFBGetLayerDefaultSurface hands out panel buffer surface 1 (now matching 1080x2340), causing alternating surface 1/2 tearing & blocking direct UBWC scanout + 2-layer MDP; (2) red rdar:45025538 fallback status bar because _UIStatusBarVisualProvider_Split1080 expects referenceScreenScale=2.88 vs 3.0 (UIStatusBarVisualProviderClassName default available in com.apple.UIKit).
- 2026-12-05 15:03 DSP-02/gemini [rdsp02b (426BC154)]: Stage 1b complete and verified on rdsp02b (kern.uuid 426BC154, task/DSP-02 @ 0e1912ac): (1) kSweetFBGetLayerDefaultSurface now returns kIOReturnUnsupported when sweetgpu/scanout enabled -> 100% direct 1:1 UBWC scanout restored (381/381 flips latched, 0 dropped, 0 nonslot, 0 ubwc err, QSEED3LITE QS_OP_MODE=0 bypassed on vig0/vig1); (2) stock com.apple.UIKit default UIStatusBarVisualProviderClassName=_UIStatusBarVisualProvider_Split1125 eliminates red rdar:45025538 status bar across SpringBoard & apps with zero Apple binary patches (also harmless on 1125x2436 fallback); (3) all visual tearing/stripes gone across Home/Settings/Safari/CC/Camera; (4) p mdp dump confirmed dma0-2 are all zeroed by ABL, ready for Stage 2 SM7250 DMA bring-up.
- 2026-12-05 15:31 DSP-02/gemini [rdsp02c (7C773B18)]: Stage 2 COMPLETE on rdsp02c (kern.uuid 7C773B18, task/DSP-02 @ 124311f6 + auto-enable commit): DMA0/DMA1 1:1 Source Split scanout works on first try for both linear and UBWC with VIG0 & VIG1 100% free! Verified: (1) p mdp dmalin 8 & p mdp dma 5 both latched cleanly across LM0+LM1 (CTL0 0x01080000/0x01080000, dma0 UBWC err 0); (2) live kern.sweet_mdp_layers=13 ran 693/693 1-layer frames on DMA0 alone (dma1=223+291+179) and 110/110 2-layer Camera/Photos frames on DMA0+DMA1 (dma2=110, fail=0), zero UBWC errors across vig0/vig1/dma0/dma1, p50=11.1ms (90Hz), 0 panics/app crashes. Next: Stage 3 3x v4 fpsbench A/B.
- 2026-12-05 15:46 DSP-02/gemini [rdsp02c (7C773B18)]: Stage 3 3x v4 fpsbench + 18-min smoke test COMPLETE on rdsp02c (kern.uuid 7C773B18, kern.sweet_mdp_layers=9, task/DSP-02 @ 8eb621d0): 100% direct DMA0 scanout (9932/9932 frames, 0 dropped, 0 nonslot, 0 UBWC errors, VIG0 & VIG1 100% free), 0 panics, 0 SpringBoard/backboardd/app crashes over 1079s uptime. 3x median vs gpu14-warm 1125x2436 baseline: GPU ms/fr 5.30 -> 4.81 (-9.2%), GPU busy 19.8% -> 17.9% (-9.6%), swap->latch p50 14.46 -> 13.70 ms (-0.76 ms), backboardd CPU 37.8% -> 33.9% (-10.3%), SpringBoard CPU 12.7% -> 11.7% (-7.9%), Settings scroll 97.9% on-time (gpu>vs 0.0%). Spun off DSP-03 for Control Center portrait centering shim. Ready for merge/manifest decision.
- 2026-12-05 16:06 DSP-02/gemini [rdsp02c (7C773B18)]: Found & fixed missing HakiosMetal optimization at 1080x2340: HM_GATE_FLAG_SURF defaulted to 1125x2436 in phone/hmetal/redfin/native_adreno_transport.cpp:96, leaving backboardd unflagged (scangate_flag_pid=0 -> stalled offscreen submits + sweet_app_gpu_gate throttled backboardd itself). Setting HM_GATE_FLAG_SURF=1080x2340 in /var/local/hmetal/env (pa put) restored flag display=159 bare=2 unflagged=0 and produced huge wins on dsp02-dma-gate2: GPU 4.42 ms/fr (-16.6% vs 5.30), GPU busy 16.6% (-16.2%), backboardd CPU 30.5% (-19.3%), pages 85.4% (gpu>vs 10.6%->3.3%, gpu p95 9.3ms), cc 85.1% / 40.0 fps / lost/s 184 (-17%), close 96.4% (gpu 8.3->4.9ms), close2 90.6%, open2 35.3%->73.6% (beats GPU-13 73.0%). Also committed fast 2-reg SRC0/SRC2 flip cache in sweet_mdp_pipe_cfg (0b84fa2c).
- 2026-12-05 16:17 DSP-02/gemini [rdsp02d (218D689C)]: Merged to main (90e2022b). Live RAM-booted rdsp02d (kern.uuid 218D689C-3055-3D95-8805-8010C41656F6, sweetfbx=775, auto kern.sweet_mdp_layers=9, steady-state SRC0/SRC2 fast-flip cache, state/redfin.toml [boot] updated + HM_GATE_FLAG_SURF=1080x2340 promoted, [flashed] rstr07c untouched). Verified 100% UBWC 1:1 DMA0/DMA1 scanout (VIG0+VIG1 free, 0 UBWC err, flag display 100%, unflagged 0); fpsbench vs GPU-13: GPU ms/fr 5.30->4.42 (-16.6%), GPU busy 19.8%->16.6%, backboardd CPU 37.8%->30.5%, swap->latch p50 14.46->13.80 ms. Control Center portrait centering spun off to DSP-03.
