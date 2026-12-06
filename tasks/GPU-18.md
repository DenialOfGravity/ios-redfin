# GPU-18: Photos media playback & thumbnail glitch, >360p Safari video, and Google Maps blank vector canvas

| | |
|---|---|
| State | done |
| Owner | GPU-18/antigravity |
| Branch | `task/GPU-18` (worktree `~/wt/GPU-18`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (fixes remaining everyday media/app rendering regressions in Photos, Safari & Google Maps after GPU-16) / 3/5 |
| Phone use | medium (oslog + sweettrace + RAM boot / HakiosMetal hot-reload + Photos/Safari/Google Maps eyeball) |
| Owner needed | light (eyeball Google Maps vector map, Photos grid scrolling, Photos video playback, and Safari YouTube >360p) |
| Depends on | GPU-16 (merged `a37e3c35`, `rgpu16c`), DSP-06 (merged `5301f322`) |
| Related | DSP-07 (VIG0 NV12 & M2Scaler/VIG1 isolation), GPU-14 (`HM_ZERO_UNBOUND`), MED-03, KMV-01; `pa learnings gpu`, `pa learnings display` |
| Kernel changes | `xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp`, `xnu/src/iokit/Kernel/arm/SweetM2Scaler.cpp` (plus `HakiosMetal` `render.cpp`/`compute.cpp`) |

## Problem

Owner eyeball verification on `rgpu16c` (XNU `ed09334298` + `HakiosMetal` `4640c610f8`, 2026-12-06) confirmed Apple Maps and Safari page scrolling/tiling are smooth with zero GPU pool refusals, leaving four media/rendering issues tracked here:

1. **Google Maps (`maps`) shows a completely blank beige canvas (confirmed `HakiosMetal` draw refusal):**
   - **Live evidence (`/var/local/hmetal/log/maps.log`, PID 1436 on `rgpu16c`):** Not a network/tile-loading issue — Google Maps loads all vector geometry (hundreds of draws/frame: `891`, `2535`, `567` vertices, `101.4 MB` pool with `49.1 MB` textures and `0` pool refusals), and `HakiosMetal` refuses **every** vector draw call (`18.7 MB` of logs):
     `refused: a draw of main0+main0, primitive 3, 891 vertices from 0, 1 instance(s), load 1 store 1, 26 vertex and 26 fragment buffer slots: main0 indexes 32 constant buffers: Metal's buffer table has 31 [pipeline (no label): vs function, fs function]`
   - **Root cause (`phone/hmetal/upstream/src/render.cpp:189`, `compute.cpp:153`):**
     - Google Maps cross-compiles its vector shaders (`main0+main0`) via SPIRV-Cross, binding up to `[[buffer(25)]]` (`spvBufferSizeConstants`, hence `26 vertex and 26 fragment buffer slots`) while declaring an auxiliary SPIRV-Cross constant buffer at `[[buffer(30)]]` (e.g. `spvSwizzleConstants`, setting `nir->info.num_ubos = 31` at `phone/hmetal/mesa/air/air_to_nir.c:6852`) **plus** either a shader-scope `constant` lookup table (`constantDataSize > 0`, for which `ir3` appends `cs->consts_ubo` at `idx = 31` -> `k.constantDataUbo = 32`, `cs->num_ubos = 32`) or an internal AIR/SPIRV-Cross binding at index `31`.
     - `uboDescriptors()` (`render.cpp:848`) and `compute.cpp:157` **already** populate `s.k.constantDataUbo` from `program + constantDataOffset` and emit `ST6_UBO` descriptors directly via `CP_LOAD_STATE6`, yet `checkStage()` (`render.cpp:189`) and `compute.cpp:153` reject `k.numUbos > kMaxVertexBuffers` (`32 > 31`) before `uboDescriptors()` runs!
     - Also check `render.cpp:857` / `compute.cpp:171`: if `main0` declares `[[buffer(30)]]` (or `[[buffer(31)]]`) as a predicate-gated / unused SPIRV-Cross buffer while only binding `0..25`, ensure unbound auxiliary slots above `_vsHighest`/`_fsHighest` emit a safe zero-length `(0, 0)` UBO descriptor (which Adreno `ldc` bounds-checks to `0`) rather than refusing when `constantDataUbo` is pushed or absent. Check `fake_gpu.cpp` `ST6_UBO` array bounds for `>= 32` UBO slots in unit tests.

2. **Photos (`MobileSlideShow`) thumbnail glitch / pop-in flash:**
   - Survived `GPU-16`'s `HM_YCBCR_SYNC=3` (post-submit `waitFence`), per-row `dc cvac` on `IOSurface`-backed `Texture::replace` / `replaceSlices`, and atomic `IOSurface` `seed` (`+0xc`) increments on GPU writes.
   - **Lead 2A — `sweet_scan_wait_surfaces` steady-state frontbuffer race (`xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp:6877`):** `sweet_scan_wait_surfaces` gates waiting on `if (hit != 0 && (sweet_scan.flipping != NULL || sweet_scan.next != NULL || sweet_scan.laterN != 0))`. During the ~8 ms steady-state scanout window after `PINGPONG0_DONE` (`flipping == NULL`), it returns immediately even when `hit == 1` (`shownAux`), allowing `MobileSlideShow` (`PXGMetalRenderer` rendering directly into a `1125x2436` detached `CAMetalLayer`) to overwrite the live frontbuffer on `DMA0` mid-scanout if `CAMetalLayer` recycles a drawable early.
   - **Lead 2B — `PXGMetalRenderer` sprite-atlas / `SweetM2Scaler` coherency / YCbCr plane sampling:** `PhotosUICore` (`PXGMetalTextureConverter` / `PXGMetalRenderer`) packs decoded thumbnails into sprite atlases via `MTLBlitCommandEncoder` (`copyFromBuffer:toTexture:`, `generateMipmapsForTexture:`), `AppleJPEG` / `AppleM2ScalerCSCDriver` (`xnu/src/iokit/Kernel/arm/SweetM2Scaler.cpp:1141`, where `m2_cpu_fallback` skips `m2_flush_surface_poc(src)` when `cohWriteFence == 0 && cohClean == 0`), and `'420f'` YCbCr planes (`HM_PLANE_NATIVE` / `HM_PLANE_SHADOW`). Also evaluate zero-copy 2-plane YCbCr sampling (`R8Unorm` + `RG8Unorm` NIR lowering in `HakiosMetal`) to eliminate intermediate `ycCopy_` `RGBA8` decode passes.

3. **Photos (`MobileSlideShow`) media/video does not play in UI:**
   - CLI `avplay` on the same boot (`rgpu16c`) decoded and played `/var/mobile/Media/DCIM/100APPLE/IMG_0309.MOV` (`24` frames in `4.1 s`, `HM_YCBCR=gpu`, `0` GPU faults), yet tapping Play inside Photos does not advance/play media in the UI.
   - **Lead 3A — Detached NV12 (`'420v'`/`'420f'`) layer drop in `SweetFramebuffer` (`xnu/src/iokit/Kernel/arm/SweetFramebuffer.cpp:2835, 2842, 9086, 9437, 9520`):** `SweetFramebuffer` (`sweetscaling=1`) advertises `IOMFBScalingLimits` with `YUVLayer` `MaxSrcRectWidth = 4096` (exceeding `VIG0`'s single-pipe hardware max of `2560`), prompting QuartzCore to detach `AVPlayerLayer` (`'420v'`/`'420f'`). Whenever direct scanout rejects a swap (`sw > 2560` on 4K video, >3 layers when Photos scrubber/chrome overlays are visible, or scaling fallback) — or hits the live `VIG0` NV12 `SSPP_OP_MODE` bug tracked in `DSP-07` (`SweetFramebuffer.cpp:4516`) — `presentGPULayers` / `presentCPU` reject non-`BGRA` surfaces and silently drop the video layer.
   - **Lead 3B — `FigPlayer` / `mediaserverd` / `VideoToolbox` / `AppleM2ScalerCSCDriver` / audio timebase stall:** Check `pa oslog MobileSlideShow` + `pa oslog mediaserverd` when starting playback in Photos (`1080p` `IMG_0308.MOV` vs `4K` `IMG_0309.MOV`). Specifically check whether `AppleM2ScalerCSCDriver` returns `kIOReturnUnsupported` (`SweetM2Scaler.cpp:410` `m2_get_geom` on an unhandled pixel format — fatal in `VideoToolbox` with no software fallback), whether `SweetVenus` (`vtvenus.dylib`) stalls on sandbox/session setup, or whether `AVPlayer`'s `RedwoodAudio` master clock fails to advance `rate` from `0` to `1`.

4. **Safari / browser video capped at 360p on YouTube (`m.youtube.com`):**
   - `360p` plays smoothly in Safari on `rgpu16c`, so basic `<video>` compositing and audio work, but YouTube only offers `360p` (`itag 18` progressive MP4 `avc1`+`mp4a`).
   - **Lead 4A — iOS 16 Mobile Safari MSE / HLS capability & codec negotiation:** On iOS 16.7 iPhone UA, standard `MediaSource` (MSE) is disabled by default in WebKit (Apple shipped `ManagedMediaSource` in iOS 17.1+ and only enabled classic MSE on iPadOS or via WebKit internal/experimental MediaSource preferences), so YouTube relies on adaptive HLS (`m3u8`) or MSE capability probes (`MediaCapabilities.decodingInfo` / `HTMLMediaElement.canPlayType` / `FairPlay` `AirFair` absence) to unlock `720p`/`1080p`. Determine via `WebKit` / `com.apple.WebKit.GPU` logs why >360p streams are withheld without patching third-party site JS/content.
   - **Lead 4B — Sandboxed `com.apple.WebKit.GPU` hardware decode (`SweetVenus`):** `WebKit.GPU` runs sandboxed and currently falls back to CPU software H.264 decode if `SweetVenus` IOKit user-client open is blocked by sandbox/entitlement checks or `VTAllowSandboxedDecode`. Enabling hardware decode in `WebKit.GPU` + clean NV12 presentation ensures `720p60`/`1080p60` runs cool and smooth once unlocked.

## Goal

1. Render Google Maps (`maps`) vector tiles, roads, and labels cleanly with zero `numUbos` draw refusals.
2. Eliminate the thumbnail glitch / pop-in flash when opening and scrolling the Photos (`MobileSlideShow`) library grid.
3. Restore smooth UI video/media playback inside Photos (`1080p` and `4K` `.MOV`/HEVC/H.264 clips, both with and without UI overlay controls).
4. Unlock and smoothly play >360p (`720p`/`1080p`) video in Mobile Safari (`m.youtube.com` and standard HTML5/HLS/MSE video) using platform/system mechanisms only (no site-specific hacks).

## Steps

1. **Fix Google Maps 32-UBO draw refusal in `HakiosMetal` (`render.cpp:189`, `compute.cpp:153`):**
   - Inspect `main0`'s exact UBO layout (whether `k.constantDataUbo == 32` alongside `[[buffer(30)]]` or an AIR resource at index `31`), allow `constantDataUbo` at slot `31` (`k.numUbos == 32` when `k.constantDataUbo == 32`, or up to Adreno `ST6_UBO` limit if AIR declares `[[buffer(31)]]`), and ensure unbound SPIRV-Cross high auxiliary UBO slots emit `(0, 0)` zero-size descriptors cleanly.
   - Add a `render_test.cpp` + `compute_test.cpp` regression test (`[[buffer(30)]]` + `constantDataUbo == 32`, with slots `26..30` unbound) and verify live in Google Maps (`0` refusals in `/var/local/hmetal/log/maps.log`, roads/labels visible).
2. **Reproduce & capture ground-truth traces for Photos & Safari on `rgpu16c` (`pa start GPU-18`):**
   - Capture `pa oslog MobileSlideShow`, `pa oslog mediaserverd`, `pa klog`, and IOMFB swap/reject counters while (a) scrolling the Photos grid and (b) tapping Play on both `1080p` (`IMG_0308.MOV`) and `4K` (`IMG_0309.MOV`) videos in Photos.
   - Capture `pa oslog com.apple.WebKit.GPU`, `pa oslog MobileSafari`, and `mediaserverd` logs when loading a multi-resolution YouTube video in Safari; inspect WebKit preferences (`MediaSourceEnabled` / `MediaCapabilities` / HLS manifest selection) and `SweetVenus` user-client open status in `WebKit.GPU`.
3. **Fix Photos UI video playback (coordinate with `DSP-07` if touching `SweetFramebuffer.cpp`):**
   - Fix whichever combination Step 2 proves is blocking Photos playback: `IOMFBScalingLimits` (`MaxSrcRectWidth` <= `2560` so 4K NV12 composes via Metal instead of detaching into a dropped swap, plus `VIG0` NV12 `SSPP_OP_MODE` / `presentGPULayers` NV12 fallback), `SweetM2Scaler` unhandled format fallback, `SweetVenus` session decode, or `AVPlayer` audio timebase start.
4. **Fix Photos thumbnail glitch:**
   - Isolate whether the glitch is scanout tearing (`sweet_scan_wait_surfaces` steady-state `shownAux` race or `PXGMetalRenderer` drawable count) vs texture/atlas coherency (`PXGMetalTextureConverter` blit/mipmap sync, `SweetM2Scaler` CPU fallback cache clean, or `'420f'` `ycCopy_` lifetime).
   - Apply the minimal kernel / `HakiosMetal` fix (and evaluate native 2-plane NIR YCbCr sampling if `ycCopy_` churn is implicated) and verify on host tests (`412/412` + `17/17` + `216/216` on `a635` and `a620`).
5. **Unlock & verify >360p Safari video:**
   - Enable the clean system-level path for >360p adaptive streaming in iOS 16 WebKit (e.g., WebKit `MediaSource` / codec capability / `VideoToolbox` sandboxed `SweetVenus` decode access) without any site-specific content scripts or third-party workarounds.
   - Verify `720p`/`1080p` playback in Safari (`0` pool refusals, low CPU, hardware `SweetVenus` decode active where supported).
6. **Regression & owner eyeball gate:**
   - Run the mandatory 10-minute smoke gate (`0` panics, `metal: all on hm`, `0` pool refusals across `Safari + Photos + Camera + Apple Maps + Google Maps`) and request owner eyeball sign-off on Google Maps, Photos thumbnails, Photos video playback, and Safari >360p video before updating `state/redfin.toml` and merging.

## Done when

- Google Maps renders vector maps, streets, labels, and panning/zooming cleanly with `0` draw refusals in `maps.log`.
- Photos library grid opens and scrolls cleanly with no thumbnail corruption/flash.
- Tapping Play on `1080p` and `4K` videos in Photos starts playback promptly with working audio, scrubber controls, and smooth video frames (`0` dropped detached NV12 swaps).
- Safari plays YouTube (and standard adaptive web video) at `720p`/`1080p` smoothly without third-party/site-specific hacks.
- Host test suites, `mosaic.sh`, and a 10-minute phone smoke + multi-app concurrency pass with `0` panics and `0` GPU pool refusals; owner eyeball confirms all four fixes.

## Stop and report if

- Unlocking >360p on YouTube in iOS 16.7 Mobile Safari turns out to require FairPlay DRM (`AirFair`) or a YouTube-side UA allowlist that cannot be satisfied cleanly through standard WebKit/system media capabilities (report exact WebKit/MSE/HLS findings so the owner can decide policy).
- Changes to `SweetFramebuffer.cpp` collide with an active `DSP-07` worktree (coordinate branch merge base first).

## Result log
- 2026-12-06 15:13 GPU-18/antigravity [rtr-0007 (3B9F4BAA)]: Ready for coordinator integration on task/GPU-18 (HEAD 74929244, pure HakiosMetal, zero kernel edits). (1) Google Maps (c084586f): dense UBO compaction for A620 20-slot ST6_UBO limit + MTLVertexStepFunctionConstant + cache format 4; hardware probe s15..s34 PASS, maps.log 0 refusals, 0 faults. (2) Photos 1080p/4K playback: verified resolved by DSP-07 rtr-0007 (IMG_0308.MOV 163/163 SweetVenus frames + IMG_0309.MOV 4K, rate=1.0, 0 dropped swaps). (3) Photos thumbnail glitch (74929244): deferred CPU-staged UBWC freshen() to pre-submit buffer, forced DontCare depth/stencil store on mid-encoder GMEM splits, and added per-buffer Kernel::bufferWriteMask stopping ycbcr_decode from bumping read-only 420f IOSurface seeds; MobileSlideShow gmem splits -> 0, 1.0 pass/buf, 420f seeds stable (1->1), -35% GPU time. (4) Safari >360p stop condition: YouTube VOD serves no HLS on iPhone UA (only 360p itag 18 + MSE adaptiveFormats); even with WebKitExperimentalMediaSourceEnabled=1, AVFCore -[AVStreamDataParser init] (0x19592b4e0) hard-gates MSE to MGCopyAnswer(DeviceClass)==iPad (stock iOS 16.7 iPhone limitation; Safari <video> already uses SweetVenus HW decode in mediaserverd). Host tests 412/412 + 17/17 + 216/216 on a635 & a620; overlay dropped.
- 2026-12-06 15:46 GPU-18/antigravity [rtr-0007 (3B9F4BAA)]: merged: 5b3c2dee (task/GPU-18 bb4245a5, HakiosMetal task_GPU-18-7492924496) into main; Google Maps 20-slot ST6_UBO compaction + MTLVertexStepFunctionConstant (0 refusals), Photos deferred UBWC freshen + GMEM mid-split DontCare depth store + per-buffer bufferWriteMask (0 splits, constant seed, -35% GPU busy), Photos 1080p/4K playback verified resolved on DSP-07 rtr-0007, mosaic 16/16 exact, host 412+17+216 PASS A635/A620; Safari >360p YouTube root-caused to stock iOS 16.7 AVStreamDataParser iPad-only MSE gate; owner accepted merge while away from phone, hands-on eyeball & Safari policy call tracked in RES-02
