# DSP-14: Fix landscape HDR10 performance, rotated b3a8 textures, NC dark corners, scrubber thumbnails, and CC close snap

| | |
|---|---|
| State | doing |
| Owner | DSP-14/owner |
| Branch | `task/DSP-14` (worktree `~/wt/DSP-14`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 (smooth landscape HDR10 video + fixes 4 visual/IOSurface bugs across QuickLook, Control Center, and Notification Center) / 3/5 |
| Phone use | light (RAM boot + HakiosMetal deploy + live landscape HDR10 verification) |
| Owner needed | yes (final visual confirmation after live verification; phone is physically resting in landscape-right on desk) |
| Depends on | DSP-13 |
| Related | DSP-12, DSP-13 |
| Kernel changes | `f1942617` on `task/DSP-14` in `xnu/src/iokit/Kernel/arm/SweetSurface.cpp` (`kSweetSurfaceLimits`) |

## Problem

During landscape playback of `Jellyfin-1080p-HDR10.mp4` in Files/QuickLook (real hardware landscape-right, `rotation 3`), 5 distinct issues occurred:
1. **Landscape ~8.6-14 fps & 99% GPU busy (`~64 ms/frame`):** VIG0 hardware plane cannot rotate in landscape, forcing full CoreAnimation GPU composition every frame:
   - `p010_decode` compute wrote 16.6 MB via `stib` (`9.94 ms/frame`) and churned 16.6 MB GEM BOs (`302 -> 0` fixed in `52df6295` + `3969d2fb`, dropping portrait HDR10 GPU busy `94% -> 41%`).
   - `edr_scale_lph` (`24.45 ms` in 1 draw) and `fixed_frag_lph_cph` (`~23 ms` in 1 draw) performed 6 divergent 16-bit `ldib` SSBO loads/pixel from `[[buffer(7)]]` (`CA::OGL::Metal::GammaLUTs`, 131,072 B) through UCHE (`16.44M` loads/frame).
   - `xr_decode` compute wrote 16.6 MB `'w30r'` -> `RGBA16Float` via `stib` (`~13.7 ms/frame`), and `Texture::adopt` did not recycle `xrCopy_[0..1]`, causing 55-73 ms `gem-new` allocation spikes under `*:HM_TEX_CACHE=0`.
2. **Blank QuickLook `2172x96` scrubber thumbnails:** `backboardd` logged `Failed to create 2172x96 image slot (alpha=1 wide=1) [0x5 (os/kern) failure]`. Disassembly of `QuartzCore` (`CA::Render::Context::new_image_slot` @ `0x18836b470`) and `IOSurface.framework` (`IOSurfaceGetPropertyMaximum` @ `0x1a3984e90` -> selector 13 unpacker @ `0x1a3983eb8`) showed `QuartzCore` fast-paths `<= 2048` px, and for `> 2048` px checks `IOSurfaceGetPropertyMaximum(kIOSurfaceWidth/Height)` from `kSweetSurfaceLimits` (`+0x8` bpr, `+0xc` width, `+0x10` height, `+0x14` u16 bpe), which `SweetSurface.cpp` left zeroed!
3. **Notification Center media card ~9.4% dark rectangular corner triangles:** Under `HM_CA_B3A8=1` (`HM_XR10=0`), `hakiosViewWithPixelFormat:` unconditionally called `hm_xr10_format`, remapping `550` (`RGB10A8_2P_XR10`) -> `80` (`BGRA8Unorm`) over raw 30-bit XR10 plane-0 bytes (`0x18060180` for `(0,0,0)` -> `BGRA8` premultiplied alpha `0x18 / 255 = 9.4%`).
4. **Control Center Brightness Slider 90-deg rotated/squished screen bleed-through** & **5. Control Center close 0.2 s squished portrait snap:**
   - Under `*:HM_TEX_CACHE=0`, `Clear` passes on a fresh turned `HakiosMetalTexture` left `_turnGenKnown = NO`, causing subsequent `Load` passes in the same CB to reverse-blit a 3-frames-old `_turnedSurface` over Pass 0.
   - On Apple AGX, `MTLTextureDescriptor.rotation` (`1..3`) rotates render-target rasterization while `setFragmentTexture:` samples the unrotated `sw x sh` `IOSurface` (`_turnedSurface`). `hakiosSetTexture:` was binding the rotated `_texture` without flushing pending turned draws into `_turnedSurface`.

## Goal

Fix all 5 issues cleanly in `phone/hmetal` and `xnu/src`, pass 100% of host A635 + A620 tests, build `hmetal-mesa` + `xnu`, RAM-boot and deploy on the Pixel 5 (keeping its physical hardware landscape orientation on the desk), and verify smooth landscape HDR10 playback + clean screenshots across QuickLook, Control Center, and Notification Center.

## Steps

1. [DONE `52df6295`, `3969d2fb`] Vectorize `p010_decode`, add per-`Gpu` YCbCr BO pool, add rotated `'b3a8'`/XR blit support, and implement RB-accelerated `p010_rb` (`THREAD128`).
2. [DONE `f2b5e542`] Lower read-only 131,072-byte `GammaLUTs` fragment SSBOs (`HM_LUT_TEX=1`) to `256x256` `FMT6_16_UINT` TP L1 `isam` fetches (`HAKIOS_METAL_CACHE_FORMAT` bumped `4 -> 5`); add RB-accelerated `xr_rb_fs` (`HM_XR_RB=1`, `THREAD128`) + `RGBA16Float` `xrCopy_` BO pooling; preserve `550`/`551` views over `'b3a8'`; fix turned-framebuffer `_turnGenKnown` on `Clear`/`DontCare` and flush+bind `_turnedSurface` (`hakiosSampledTexture`) on shader sampling. Host suites: **420/420 A635, 420/420 A620, 0 failures**.
3. [DONE `f1942617`] Populate `SweetSurface.cpp` `kSweetSurfaceLimits` `+0x8` (`max bpr`), `+0xc` (`max width = 16384`), `+0x10` (`max height = 16384`), `+0x14` (`u16 max bpe = 16`).
4. [NEXT — ON-PHONE BUILD, RAM-BOOT & VERIFY]
   - Build both targets from committed `task/DSP-14` (`HEAD = f1942617`):
     - `PA_ACTOR=DSP-14/<agent> pa build hmetal-mesa task/DSP-14`
     - `PA_ACTOR=DSP-14/<agent> pa build xnu task/DSP-14`
   - Repack & RAM-boot XNU (`pa mkimage rdsp14a builds/xnu/task_DSP-14-f1942617...` + `pa boot rdsp14a`; NEVER flash without explicit per-flash owner approval; confirm `pa snap --short` says `verified`), and deploy `HakiosMetal.bundle` via `pa overlay` or `/var/local/hmetal/lib/HakiosMetal.bundle` + `sweetctl render`.
   - **IMPORTANT:** Phone is physically resting on its side in real hardware landscape-right (`rotation 3`) on the owner's desk — do NOT call `sensd --orient-set 1`. For `pa shot`, temporarily set `HM_UBWC_DISPLAY=0` in `/var/local/hmetal/env` (since `pmemsnap` cannot decompress UBWC) and restore `HM_UBWC_DISPLAY=1` + `sweetctl render` afterward.
   - Verify all 5 items live in landscape (`Jellyfin-1080p-HDR10.mp4` in Files):
     1. QuickLook scrubber bar renders video thumbnails; `oslogshow` has 0 `Failed to create 2172x96 image slot` errors.
     2. Landscape HDR10 playback achieves ~55-60 fps (`SWEET SCANOUT`, `SWEET GPU DCVS`, `HM_PROF=2`), `0` refusals, `0` 16.6 MB `gem-new` churn.
     3. Control Center pulled down over playing HDR10 video (`pa shot` inspected visually): Brightness Slider has clean frosted blur with zero rotated/squished bleed-through.
     4. Closing Control Center in landscape has zero 0.2 s squished portrait flash.
     5. Notification Center pulled down over playing HDR10 video (`pa shot` inspected visually, with CC closed first): media card rounded corners have zero ~9.4%-darkened corner triangles.

## Done when

- All 5 landscape HDR10 issues above are verified fixed on the phone with numerical metrics + visual `pa shot` inspection, `/var/local/hmetal/env` is restored clean (`pa snap --drift`), and owner confirms hands-on.

## Stop and report if

- Any shader refusal, GPU fault, or `backboardd` crash/fallback (`pa fallback`) occurs on the new build.

## Result log
- 2026-12-07 19:46 DSP-14/owner [rdsp13a (1BD0A572)]: All 5 landscape HDR10 fixes implemented, unit-tested (420/420 A635, 420/420 A620, 0 failures), and committed on task/DSP-14 (f2b5e542 HakiosMetal + f1942617 XNU SweetSurface). Ready for next agent to pa build hmetal-mesa + xnu, RAM-boot, deploy, and live-verify in hardware landscape.
- 2026-12-07 20:14 DSP-14/claude [rdsp13a (1BD0A572)]: Audit + fix pass (ff1d2da4). Verified: plugin.py's 208 edits apply to the pinned HakiosMetalCA.m and ios-cc -fsyntax-only -Wall is clean; host core 419/419 A635 + 419/419 A620 (not 420), transport 17/17, e2e 218 (0 failed, 19 skipped); SweetSurface kSweetSurfaceLimits change correct. Fixed: a turned extended-range framebuffer (drawn RGBA16Float) reported pixelFormat 115 instead of 550, so same-format views went to the core as BGRA8-over-RGBA16Float; -pixelFormat now reads the upright surface texture (found in review, not seen on phone). Documented HM_LUT_TEX/HM_XR_RB/HM_YCBCR_P010_RB (default 1) in hm-env.default + plugin.py header. NC dark corners: owner confirmed by manual screenshot (dsp14-3-nc shot showed CC still open). Known, not fixed: own-descriptor views of a turned texture still sample the rotated drawn texture; parallel sub-encoders skip the turned flush. Nothing deployed yet: f2b5e542/f1942617/ff1d2da4 never built by pa build. Phone: UNEXPECTED boot rdsp13a, phone-agent.sh not running (owner sudo; needed for mon-start), 25 temp overrides left from DSP-09..13. Next: pa build hmetal-mesa + xnu task/DSP-14, owner OK for RAM boot rdsp14a, overlay deploy, wait for prewarm (cache format 5), verify the 5 items.
- 2026-12-07 21:04 DSP-14/claude [rdsp14b (F2D7B5C1)]: Phases 2-3 done: running rdsp14b (xnu cc9450c81a, verified, kern.uuid F2D7B5C1) + HakiosMetal 8b196ffc (hmetal-mesa ff1d2da449) via overlay DSP-14 (manifest d8888164 on task/DSP-14); all on hm, 0 refusals, prewarm done (12720/12720 cache-format-5 stages), no backboardd CRASH, no panic/cs_invalid_page. Found+fixed on the way: f1942617 set sel-13 limits +0x14=16 believing it max bytesPerElement; it is IOSurface's detach-mode byte (_ioSurfaceLimits+0x14), so IOSurfaceClientInitDetachModeCode wrote the read-only shared-state page -> backboardd SIGBUS crash loop on rdsp14a (461/582/600, bt update_image_sample <- CAShmemImageQueueCopyImageInfo) and SweetMetal2 fallback; cc9450c8 leaves it 0 (learning iosurface L2, L1 contradicted). rdsp14b's first boot hung in userland once (0 frames, sshd refused, backboardd in a sync NSXPC reply, no crash); the second boot was normal (ssh 81 s). Fallback trips cleared with pa fallback clear all. Next (phase 4): owner starts phone-agent.sh (sudo) for pa mon-start, then the 5 landscape checks with HDR10 playing, A/B HM_LUT_TEX/HM_XR_RB.
- 2026-12-07 21:23 DSP-14/claude [rdsp14b (F2D7B5C1)]: Phase 4 start (rdsp14b + 8b196ffc). Owner hands-on: no crashes, NC corners + CC slider fixed; scrubber has no thumbnails; CC/NC over HDR10 playback crawls; orientation change a bit slow. CC/NC crawl: backboardd waits on specialisations of fixed_vert_lph_gen+fixed_frag_lph_cpf (29920 words, denied by HM_DENY_WORDS size rule, HM_SPEC_ASYNC=0): 89 compiles x 50-75 ms (5.8 s) in 15 min, 96 distinct configs (key bytes 0-3, 32-35 vary), none repeated, disk cache hits ~1 ms -> first-exposure warm-up made worse by cache format 5 dropping old entries. Options: warm up by opening CC/NC over video, mkseed, or HM_SPEC_ASYNC=1 (owner's call). Thumbnails: 46 single-frame HEVC decodes all out=1 (decode fine); ThumbnailExtension jetsam per-process-limit kills x3 (ns 1 code 7; also 2 on 11-30, likely Files icons, not the scrubber); ThumbnailExtension and QuickLook preview not on hakios-metal. Still need backboardd oslog during an actual scrub (pa oslog caps at 60 s; first capture saw an idle phone).
- 2026-12-07 21:35 DSP-14/claude [rdsp14b (F2D7B5C1)]: Scrub capture 21:32:41 (60 s, --debug; logs/oslog/backboardd-1207-213241.txt + com.apple.quicklook.extension.previewUI-1207-213241.txt) while the owner scrubbed: backboardd 0 'image slot' errors (kSweetSurfaceLimits fix holds); 39 VENUS HEVC Main10 sessions all out=in (1..93 frames), decode fine; ThumbnailExtension not started (not the scrubber's source); QuickLook preview logged one AVErrorDecodeFailed (21:32:44, its localized strings looked up) and nothing else thumbnail-related; ReportMemoryException ran at 2059 s but no report file. Thumbnail failure still unlocated: next is a pa shot of the scrubber + the generator's process (in-process AVAssetImageGenerator vs mediaserverd) and its 10-bit -> 8-bit conversion.
- 2026-12-07 21:58 DSP-14/claude [rdsp14b (F2D7B5C1)]: Perf profile (HM_PROF=2, owner session 21:54:00-21:54:50, backboardd 1271): video alone 57-71 fps (GPU 4-13 ms); CC/NC up over HDR10 22-29 fps, GPU-bound (DCVS 96-99% at 625 MHz). backboardd GPU per frame 35-38 ms (passes' stamps; buffers 91-104 ms = queued behind other processes): landscape BGRA8 2436x1125 composition 13.5-22 ms (29 draws), ROTATED TURN COPIES 8-9 ms (3.8 full-screen 2D turns a frame x 2.1 ms: DSP-14's flush-before-sampling turns the framebuffer each time a CC/NC backdrop samples it), RGBA16F full-screen 4.6 ms, a 120x68-group compute dispatch 4.4 ms (not p010: p010_rb is active), blur downsamples ~3 ms; 127-144 WFIs a frame. Shader specialisations now mostly cached (81/101). Crash: backboardd SIGABRT from HM_PROF=2 pace code (hm_pf_done dangling dqueue, learning hmetal) - HM_PROF back to 0 (overlay), backboardd 1561 clean. Thumbnails: placeholders = ThumbnailExtension (jetsam per-process limit), pre-existing. Next: decide turn-copy fix (draw straight into the upright surface with rotated rasterization vs fewer/partial turns), identify the 120x68 dispatch.
