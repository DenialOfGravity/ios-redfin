# GPU-18: Photos media playback, thumbnail glitch, and >360p Safari video

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/GPU-18` (worktree `~/wt/GPU-18`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (fixes remaining everyday media/UI regressions in Photos & Safari after GPU-16) / 3/5 |
| Phone use | medium (oslog + sweettrace + RAM boot / HakiosMetal hot-reload + Photos/Safari eyeball) |
| Owner needed | light (eyeball Photos grid scrolling, Photos video playback, and Safari YouTube >360p) |
| Depends on | GPU-16 (merged `a37e3c35`, `rgpu16c`), DSP-06 (merged `5301f322`) |
| Related | DSP-07 (VIG0 NV12 & M2Scaler/VIG1 isolation), MED-03, KMV-01; `pa learnings gpu`, `pa learnings display` |
| Kernel changes | `xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp`, `xnu/src/iokit/Kernel/arm/SweetM2Scaler.cpp` (and/or `SweetVenus` sandbox client) |

## Problem

Owner eyeball verification of `GPU-16` (`rgpu16c` / XNU `ed09334298` + `HakiosMetal` `4640c610f8`, 2026-12-06) confirmed Maps and Safari page scrolling/tiling are smooth with zero GPU pool refusals, leaving three specific media/rendering issues spun off here:

1. **Photos (`MobileSlideShow`) thumbnail glitch / pop-in flash:**
   - Survived `GPU-16`'s `HM_YCBCR_SYNC=3` (post-submit `waitFence`), per-row `dc cvac` on `IOSurface`-backed `Texture::replace` / `replaceSlices`, and atomic `IOSurface` `seed` (`+0xc`) increments on GPU writes.
   - **Lead 1A — `sweet_scan_wait_surfaces` steady-state frontbuffer race (`xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp:6877`):** `sweet_scan_wait_surfaces` gates waiting on `if (hit != 0 && (sweet_scan.flipping != NULL || sweet_scan.next != NULL || sweet_scan.laterN != 0))`. During the ~8 ms steady-state scanout window after `PINGPONG0_DONE` (`flipping == NULL`), it returns immediately even when `hit == 1` (`shownAux`), allowing `MobileSlideShow` (`PXGMetalRenderer` rendering directly into a `1125x2436` detached `CAMetalLayer`) to overwrite the live frontbuffer on `DMA0` mid-scanout if `CAMetalLayer` recycles a drawable early.
   - **Lead 1B — `PXGMetalRenderer` sprite-atlas / `SweetM2Scaler` coherency / YCbCr plane sampling:** `PhotosUICore` (`PXGMetalTextureConverter` / `PXGMetalRenderer`) packs decoded thumbnails into sprite atlases via `MTLBlitCommandEncoder` (`copyFromBuffer:toTexture:`, `generateMipmapsForTexture:`), `AppleJPEG` / `AppleM2ScalerCSCDriver` (`xnu/src/iokit/Kernel/arm/SweetM2Scaler.cpp:1141`, where `m2_cpu_fallback` skips `m2_flush_surface_poc(src)` when `cohWriteFence == 0 && cohClean == 0`), and `'420f'` YCbCr planes (`HM_PLANE_NATIVE` / `HM_PLANE_SHADOW`). Also evaluate zero-copy 2-plane YCbCr sampling (`R8Unorm` + `RG8Unorm` NIR lowering in `HakiosMetal`) to eliminate intermediate `ycCopy_` `RGBA8` decode passes.

2. **Photos (`MobileSlideShow`) media/video does not play in UI:**
   - CLI `avplay` on the same boot (`rgpu16c`) decoded and played `/var/mobile/Media/DCIM/100APPLE/IMG_0309.MOV` (`24` frames in `4.1 s`, `HM_YCBCR=gpu`, `0` GPU faults), yet tapping Play inside Photos does not advance/play media in the UI.
   - **Lead 2A — Detached NV12 (`'420v'`/`'420f'`) layer drop in `SweetFramebuffer` (`xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp:2835, 2842, 9086, 9437, 9520`):** `SweetFramebuffer` (`sweetscaling=1`) advertises `IOMFBScalingLimits` with `YUVLayer` `MaxSrcRectWidth = 4096` (exceeding `VIG0`'s single-pipe hardware max of `2560`), prompting QuartzCore to detach `AVPlayerLayer` (`'420v'`/`'420f'`). Whenever direct scanout rejects a swap (`sw > 2560` on 4K video, >3 layers when Photos scrubber/chrome overlays are visible, or scaling fallback) — or hits the live `VIG0` NV12 `SSPP_OP_MODE` bug tracked in `DSP-07` (`SweetFramebuffer.cpp:4516`) — `presentGPULayers` / `presentCPU` reject non-`BGRA` surfaces and silently drop the video layer.
   - **Lead 2B — `FigPlayer` / `mediaserverd` / `VideoToolbox` / `AppleM2ScalerCSCDriver` / audio timebase stall:** Check `pa oslog MobileSlideShow` + `pa oslog mediaserverd` when starting playback in Photos (`1080p` `IMG_0308.MOV` vs `4K` `IMG_0309.MOV`). Specifically check whether `AppleM2ScalerCSCDriver` returns `kIOReturnUnsupported` (`SweetM2Scaler.cpp:410` `m2_get_geom` on an unhandled pixel format — fatal in `VideoToolbox` with no software fallback), whether `SweetVenus` (`vtvenus.dylib`) stalls on sandbox/session setup, or whether `AVPlayer`'s `RedwoodAudio` master clock fails to advance `rate` from `0` to `1`.

3. **Safari / browser video capped at 360p on YouTube (`m.youtube.com`):**
   - `360p` plays smoothly in Safari on `rgpu16c`, so basic `<video>` compositing and audio work, but YouTube only offers `360p` (`itag 18` progressive MP4 `avc1`+`mp4a`).
   - **Lead 3A — iOS 16 Mobile Safari MSE / HLS capability & codec negotiation:** On iOS 16.7 iPhone UA, standard `MediaSource` (MSE) is disabled by default in WebKit (Apple shipped `ManagedMediaSource` in iOS 17.1+ and only enabled classic MSE on iPadOS or via WebKit internal/experimental MediaSource preferences), so YouTube relies on adaptive HLS (`m3u8`) or MSE capability probes (`MediaCapabilities.decodingInfo` / `HTMLMediaElement.canPlayType` / `FairPlay` `AirFair` absence) to unlock `720p`/`1080p`. Determine via `WebKit` / `com.apple.WebKit.GPU` logs why >360p streams are withheld without patching third-party site JS/content.
   - **Lead 3B — Sandboxed `com.apple.WebKit.GPU` hardware decode (`SweetVenus`):** `WebKit.GPU` runs sandboxed and currently falls back to CPU software H.264 decode if `SweetVenus` IOKit user-client open is blocked by sandbox/entitlement checks or `VTAllowSandboxedDecode`. Enabling hardware decode in `WebKit.GPU` + clean NV12 presentation ensures `720p60`/`1080p60` runs cool and smooth once unlocked.

## Goal

1. Eliminate the thumbnail glitch / pop-in flash when opening and scrolling the Photos (`MobileSlideShow`) library grid.
2. Restore smooth UI video/media playback inside Photos (`1080p` and `4K` `.MOV`/HEVC/H.264 clips, both with and without UI overlay controls).
3. Unlock and smoothly play >360p (`720p`/`1080p`) video in Mobile Safari (`m.youtube.com` and standard HTML5/HLS/MSE video) using platform/system mechanisms only (no site-specific hacks).

## Steps

1. **Reproduce & capture ground-truth traces on `rgpu16c` (`pa start GPU-18`):**
   - Capture `pa oslog MobileSlideShow`, `pa oslog mediaserverd`, `pa klog`, and IOMFB swap/reject counters while (a) scrolling the Photos grid and (b) tapping Play on both `1080p` (`IMG_0308.MOV`) and `4K` (`IMG_0309.MOV`) videos in Photos.
   - Capture `pa oslog com.apple.WebKit.GPU`, `pa oslog MobileSafari`, and `mediaserverd` logs when loading a multi-resolution YouTube video in Safari; inspect WebKit preferences (`MediaSourceEnabled` / `MediaCapabilities` / `VP9` / `HEVC` / `AV1` / HLS manifest selection) and `SweetVenus` user-client open status in `WebKit.GPU`.
2. **Fix Photos UI video playback (coordinate with `DSP-07` if touching `SweetFramebuffer.cpp`):**
   - Fix whichever combination Step 1 proves is blocking Photos playback: `IOMFBScalingLimits` (`MaxSrcRectWidth` <= `2560` so 4K NV12 composes via Metal instead of detaching into a dropped swap, plus `VIG0` NV12 `SSPP_OP_MODE` / `presentGPULayers` NV12 fallback), `SweetM2Scaler` unhandled format fallback, `SweetVenus` session decode, or `AVPlayer` audio timebase start.
3. **Fix Photos thumbnail glitch:**
   - Isolate whether the glitch is scanout tearing (`sweet_scan_wait_surfaces` steady-state `shownAux` race or `PXGMetalRenderer` drawable count) vs texture/atlas coherency (`PXGMetalTextureConverter` blit/mipmap sync, `SweetM2Scaler` CPU fallback cache clean, or `'420f'` `ycCopy_` lifetime).
   - Apply the minimal kernel / `HakiosMetal` fix (and evaluate native 2-plane NIR YCbCr sampling if `ycCopy_` churn is implicated) and verify on host tests (`412/412` + `17/17` + `216/216` on `a635` and `a620`).
4. **Unlock & verify >360p Safari video:**
   - Enable the clean system-level path for >360p adaptive streaming in iOS 16 WebKit (e.g., WebKit `MediaSource` / codec capability / `VideoToolbox` sandboxed `SweetVenus` decode access) without any site-specific content scripts or third-party workarounds.
   - Verify `720p`/`1080p` playback in Safari (`0` pool refusals, low CPU, hardware `SweetVenus` decode active where supported).
5. **Regression & owner eyeball gate:**
   - Run the mandatory 10-minute smoke gate (`0` panics, `metal: all on hm`, `0` pool refusals across `Safari + Photos + Camera + Maps`) and request owner eyeball sign-off on Photos thumbnails, Photos video playback, and Safari >360p video before updating `state/redfin.toml` and merging.

## Done when

- Photos library grid opens and scrolls cleanly with no thumbnail corruption/flash.
- Tapping Play on `1080p` and `4K` videos in Photos starts playback promptly with working audio, scrubber controls, and smooth video frames (`0` dropped detached NV12 swaps).
- Safari plays YouTube (and standard adaptive web video) at `720p`/`1080p` smoothly without third-party/site-specific hacks.
- Host test suites (`412/412`, `17/17`, `216/216`), `mosaic.sh`, and a 10-minute phone smoke + multi-app concurrency pass with `0` panics and `0` GPU pool refusals; owner eyeball confirms all three fixes.

## Stop and report if

- Unlocking >360p on YouTube in iOS 16.7 Mobile Safari turns out to require FairPlay DRM (`AirFair`) or a YouTube-side UA allowlist that cannot be satisfied cleanly through standard WebKit/system media capabilities (report exact WebKit/MSE/HLS findings so the owner can decide policy).
- Changes to `SweetFramebuffer.cpp` collide with an active `DSP-07` worktree (coordinate branch merge base first).

## Result log

