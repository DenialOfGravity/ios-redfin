# GPU-16: GPU pool exhaustion/fragmentation, 4K YCbCr copy OOM, Safari white-screen, Photos thumbnail pop-in flash, and mediaserverd refusal storm

| | |
|---|---|
| State | done |
| Owner | GPU-16/antigravity |
| Branch | `task/GPU-16` |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 (unblocks Gallery video playback, Safari YouTube rendering, Photos thumbnails, and eliminates 98% CPU `mediaserverd` OOM storms) / 3/5 |
| Phone use | heavy (RAM boots + HakiosMetal / GPU pool testing with Photos, Gallery video, Safari YouTube, Camera) |
| Owner needed | yes (eyeball check on Photos grid tiles, Gallery video playback, Safari YouTube watch page) |
| Depends on | GPU-12, GPU-13, DSP-06 |
| Related | `xnu/src/bsd/dev/sweet_gpu.c`, `xnu/src/iokit/Kernel/arm/SweetAccelerator.cpp`, HakiosMetal (`HM_PURGE`, `xr: companion`, two-plane YCbCr RGBA8 copy) |
| Kernel changes | `xnu/src/bsd/dev/sweet_gpu.c`, `xnu/src/iokit/Kernel/arm/SweetAccelerator.cpp` (plus HakiosMetal as needed) |

## Problem

Owner eyeball testing on `rdsp06g` and `rdsp06h` (`kern.uuid C2481E92`, 2026-12-06) captured four linked failures under normal multi-app use (Photos + Gallery video + Safari YouTube + Camera):

1. **Gallery video playback broken (448 contiguous GPU pool OOM refusals in 2 s):**
   - `backboardd` HakiosMetal allocates a **contiguous 33,177,600 B (`3840×2160×4`) RGBA8 copy** for two-plane YCbCr 4K video textures (`IMG_0309.MOV`).
   - Even with **177 MB free** in the 920 MB pool, physical fragmentation (**52 free blocks, largest 27,776 KB < 33,177 KB**) caused 448 consecutive refusals (`223` in `backboardd`):
     ```
     2026-12-06 00:15:36.675 [ 435.939] SWEET GPU: pool (refused): total 920 MB, free 114 MB, largest free 27104 KB, 40 free blocks, in use 805 MB (peak 805)
     2026-12-06 00:15:38.599 [ 437.863] SWEET GPU: pool (refused): total 920 MB, free 177 MB, largest free 27776 KB, 52 free blocks, in use 742 MB (peak 805), refused 448
     2026-12-06 00:15:38.599 [ 437.865] |backboardd| HakiosMetal: refused (deferred): a two-plane YCbCr texture's RGBA8 copy: the driver gave no buffer of 33177600 bytes: Cannot allocate memory
     ```
   - Live client breakdown at `00:15:38.599` (total 920 MB, cap 256 MB/client, reserve 160 MB):
     - `backboardd[66]` (system): **287 MB** (peak **385 MB**, reached **481 MB** in earlier Safari+Photos run!)
     - `MobileSlideShow[640]`: **191 MB** (peak 191 MB; `68` `<8M` allocs = 167 MB)
     - `com.apple.WebKit.GPU[652]`: **168 MB** (peak 170 MB)
     - `mediaserverd[28]`: 12 MB (peak **256 MB**; hits 256 MB cap at boot!)
   - Note: `IMG_0309.MOV` is also 4K H.264 (refused by `vtvenus` `>2048 px` per `MED-03`, falling back to 2.2 fps SW decode), while 1080p `IMG_0308.MOV` decodes at 75–77.8 fps in `vtdecode` — verify 1080p playback in Photos too once pool/mediaserverd OOM is resolved.

2. **`mediaserverd` GPU pool refusal storm (997,130 refusals, 98% CPU, 908 KB/s klog flood):**
   - `mediaserverd` first hit `kern.sweet_gpu_cap_mb` (`256 MB`) at boot (`t=96.2 s`, `holds 252 MB, 482 MB free`).
   - Later `mediaserverd[706]` (holding **239 MB**) hit `kern.sweet_gpu_reserve_mb` (`160 MB free`) trying to allocate a 288 KB (`294,912 B`) buffer and spun **~5,600 refusals/sec** (`24,814` refusals in `4.4 s`; `997,130` total in the boot!), saturating 1 CPU core at `98.1%`, filling the 4 MB klog ring in 4 s (`908.6 KB/s`), and wedging media playback.

3. **Safari YouTube watch page solid white / blue-grey video box while audio plays:**
   - Recorded in `logs/eyeball-rdsp06h/PXL_20261205_231432362-safari-youtube.mp4` (`00:14:32`): YouTube search renders cleanly (`00:00`), tapping a video turns the entire viewport **solid white** (`00:01–00:03`, `00:06–00:07`) while audio plays; scrolling briefly reveals a **solid blue-grey box** where the video player sits (`00:04–00:05`).
   - At `00:14:24–00:14:33`, the GPU pool sat at **738–759 / 920 MB** (within 1 MB of the `160 MB` reserve ceiling!) with `backboardd` holding 235–385 MB (many `>8 MB` full-screen / `BGR10_XR` companion surfaces) and `WebKit.GPU` holding 168 MB. At `00:14:45` pool abruptly dropped `734 → 541 MB` (`-193 MB`).
   - Also check whether the blue-grey box / white screen is caused solely by GPU pool exhaustion/purging or also by WebKit `BGR10_XR` / video-layer compositing in `HakiosMetal` (check with pool headroom and with `M2Scaler` off/on).

4. **Photos grid thumbnails flash once when loading in / reloading (and blank tiles pop in late):**
   - Recorded in `logs/eyeball-rdsp06h/PXL_20261205_231340933-photos-grid.mp4` (`00:13:40`) and `logs/eyeball-rdsp06h/PXL_20261205_231357080-photos-switch.mp4` (`00:13:57`): *(note: the solid purple/blue squares in the grid are actual solid-colour screenshots and display correctly once settled)*. The bug is that thumbnails **flash once when loading in or reloading** (e.g. blank white tiles popping in late on app switch / scroll, then flashing).
   - Seen previously (pre-`DSP-06`) and still present on `rdsp06h` even after gating `MobileSlideShow`'s `DMA0` swapchain writes (`aux 50/55/8/9, to 0`).
   - Check: (a) `MobileSlideShow` Metal texture upload (`replaceRegion:`) / CPU-to-GPU cache flush timing or mipmap/atlas staging in HakiosMetal, (b) `HM_PURGE` / GPU pool eviction forcing thumbnail reloads when `MobileSlideShow` hits `191–195 MB` (`68` `<8M` allocs = `167 MB`).

## Evidence & Artifacts (untracked in `logs/`)

- Videos (copied to `logs/eyeball-rdsp06h/`):
  - `logs/eyeball-rdsp06h/PXL_20261205_231340933-photos-grid.mp4` — Photos grid thumbnails flashing when loading/reloading (solid purple/blue squares are real screenshots)
  - `logs/eyeball-rdsp06h/PXL_20261205_231357080-photos-switch.mp4` — App switcher into Photos showing blank tiles popping in late and flashing
  - `logs/eyeball-rdsp06h/PXL_20261205_231432362-safari-youtube.mp4` — Safari YouTube search OK → video page solid white + blue-grey video box while audio plays
- Kernel logs from the exact same `rdsp06h` (`C2481E92`) boot:
  - `logs/netlog-20261206-000910.txt` (186 MB; covers `00:09–00:17` including all 3 videos, pool client dumps at `00:15:36–00:15:38`, and 997,130 `mediaserverd` refusals)
  - `logs/klog-rdsp06h-eyeball.txt` (4 MB ring snapshot at `00:17`, showing `24,814` `mediaserverd[706]` 288 KB refusals in `4.4 s`)

## Investigation & Fix Scope

1. **Eliminate GPU pool fragmentation & OOM for large allocations (`sweet_gpu.c` / `SweetAccelerator.cpp` / HakiosMetal):**
   - Audit why `backboardd` climbs to **385–481 MB** (`26` `>8 MB` surfaces = 333 MB) across Safari + Photos — check `BGR10_XR` companion lifecycle, import/BO release timing, and whether `backboardd` keeps dead `WebKit.GPU`/`MobileSlideShow` surfaces pinned.
   - Check why `HakiosMetal` in `backboardd` copies two-plane YCbCr video into a **33.17 MB contiguous RGBA8 buffer** instead of sampling Y+UV directly (or using non-contiguous SG-mapped BOs via SMMU/GPU pagetables rather than contiguous `gpool` blocks!).
   - Investigate moving large GPU textures/buffers off the contiguous 920 MB buddy pool onto scattered 4 KB/16 KB/64 KB kernel pages mapped into the A620's per-process SMMU pagetable (eliminates both the 920 MB ceiling and 27 MB fragmentation wall!).
2. **Stop `mediaserverd` 997k-refusal spin storm:**
   - Why does `mediaserverd` allocate ~252–256 MB at boot and then spin infinitely on `294,912 B` refusals? Check `kern.sweet_gpu_cap_mb` (256 MB), `kern.sweet_gpu_reserve_mb` (160 MB), reuse-cache drain, and rate-limiting / backpressure on repeated `HakiosMetal` buffer refusals so `mediaserverd` can never flood klog at 908 KB/s or peg CPU at 98%.
3. **Root-cause Safari YouTube white screen & blue-grey player box:**
   - Reproduce YouTube search → video watch page while logging `WebKit.GPU` / `backboardd` allocations, `HM_PURGE`, `BGR10_XR`, and `VIG0` NV12 / video layer state; test A/B with larger pool headroom and with `kern.sweet_m2scaler=0` vs `1`.
4. **Root-cause Photos thumbnail pop-in / reload flash:**
   - Trace `MobileSlideShow` thumbnail texture uploads (`replaceRegion:` / `IOSurface` cache sync / mipmaps / `HM_PURGE` reloads) in HakiosMetal to eliminate the one-frame flash when tiles load or reload.
5. **Verify Gallery video playback end-to-end:**
   - Verify both 1080p (`IMG_0308.MOV`, `IMG_0303.MOV`) and 4K (`IMG_0309.MOV`) playback inside Photos (`MobileSlideShow`) with zero `33177600 B` refusals and zero `mediaserverd` OOM storms.

## Done when

- Gallery 1080p and 4K video playback works cleanly in Photos with zero `HakiosMetal: refused` / `SWEET GPU: pool: no ...` errors.
- Safari YouTube search → video watch page renders video and page UI reliably (no white screen or solid blue-grey player box).
- Photos grid thumbnails load/reload cleanly without flashing on pop-in or scroll.
- `mediaserverd` never enters a GPU refusal spin loop under Photos + Safari + Camera multi-app load.
- Owner eyeball verification passes.

## Result log

- 2026-12-06 00:19 DSP-06/gemini [rdsp06h (C2481E92)]: Created from owner eyeball videos (`logs/eyeball-rdsp06h/`) and logs (`logs/netlog-20261206-000910.txt`, `logs/klog-rdsp06h-eyeball.txt`).
- 2026-12-06 02:51 GPU-16/gemini [rgpu16b (E9E0708E)]: rgpu16b (a24234e3) + hmetal-mesa (3186691c) verified on device: 48MB SG IOMultiMemoryDescriptor hardware test passed (0 bad pages, 0 leak, dc zva WC ok), Safari backboardd bounded ~201-234MB with reuse hits, mediaserverd peak 257MB with 0 refusals under Safari+Photos+Camera, HM_YCBCR_SYNC=3 + HM_PURGE background live; ready for owner eyeball check
- 2026-12-06 04:02 GPU-16/antigravity [rgpu16c (B5AF667C)]: rgpu16c (XNU ed09334298, kern.uuid B5AF667C) + HakiosMetal 4640c610f8 verified on device (>10 min uptime, 0 panics, metal: all on hm, mosaic 16/16 exact): (1) fixed Safari partial/blank pages & missing YouTube controls by removing GPU-11's Safari/WebKit HM_CA_B3A8=0 regression, extending sweetsurf10=1 to WebKit.GPU+MobileSafari ('w30r'/'b3a8' -> 1-plane 'BGRA'), and bumping IOSurface seed (+0xc) on GPU writes in SweetSurfaceCoh (skipping redundant FB dcache cleans when cohClean=1); (2) fixed multi-app pool exhaustion by un-gating low-pool cacheDrop/heapTrim in CommandQueue::maybeTrim, adding 5s XPC idle purge timer (fired in WebKit.GPU: 13.55 MiB trimmed -> 15 MB held), setting backboardd HM_RT_CACHE=32 + IDLE_S=10, and adding dc cvac on IOSurface Texture::replace/replaceSlices; (3) concurrent Safari (apple.com -> Wikipedia -> YouTube watch page, 711 imports) + 4K video (IMG_0309.MOV 24 fr) + Photos + Camera + Maps stress test: WebKit.GPU 23 MB (peak 89, refused 0), backboardd 106 MB (peak 178, refused 0), Photos 14 MB (refused 0), Maps 174 MB (refused 0, vs 1260 on rgpu16a); manifest & docs committed on task/GPU-16 (aa5cba52), ready for owner eyeball check before merge to main.
- 2026-12-06 10:52 GPU-16/antigravity [rgpu16c (B5AF667C)]: merged: task/GPU-16 (aa5cba52) into main (a37e3c35); rgpu16c (ed09334298, B5AF667C) + HakiosMetal 4640c610f8 owner-verified: Maps smooth, Safari page scrolling & tiles smooth, 0 pool refusals across Safari+Photos+Camera+Maps (WebKit.GPU 23MB, backboardd 106MB); residual Photos media playback + thumbnail glitch and Safari >360p video spun off to GPU-18
