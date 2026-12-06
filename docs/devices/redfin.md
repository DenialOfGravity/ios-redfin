# Google Pixel 5 (redfin): status

Made by `tools/docs-gen.py redfin` from [devices/redfin/device.conf](../../devices/redfin/device.conf); edit that file, not this page.

| | |
|---|---|
| title | Google Pixel 5 |
| vendor | Google |
| soc | sm7250 (lito, Snapdragon 765G, Adreno 620) |
| ios | iOS 16.7.16 (iPhone X userland) |
| baseline | rint01 (flashed to the boot slot 2026-11-30; kernel main 429c422434; state/redfin.toml [boot]) |
| boot | docs/boot.md (test images RAM-booted with fastboot boot; the boot slot holds the baseline) |
| firmware | pull-firmware.sh (output fw-redfin/, git-ignored) |
| soc-args | pull-soc.sh + tools/soc-args.py --check (SoC addresses the code hard-codes vs the phone's DT) |
| work | tasks/INDEX.md (what is being done about the partial and missing ones) |

## Subsystems

16 works, 9 partial, 1 missing (of 26).

| Subsystem | State | Notes |
|---|---|---|
| boot | works | RAM-only fastboot boot of the shim + XNU payload into iOS on userdata; baseline in the boot slot; power and volume keys; Slide to Power Off powers off, Restart reboots to fastboot (PWR-06) |
| display | works | S6E3HC2 cmd-mode DSC panel, 1080x2340 at 90 Hz; iOS draws a 375 pt 1125x2436 canvas, scanned out 1:1 on DMA0-2 (Source Split, up to 3 UI layers) and scaled to the panel by destination scalers DS0/DS1 (DSP-02, DSP-04, DSP-05); IOMFBScalingLimits + VIG0 scaled RGB & NV12 CSC_10BIT path enabled (DSP-05: fpsbench open 74.8->90.3%, close GPU p50 9.9->5.3 ms); HakiosMetal queries canvas size dynamically from IOMobileFramebuffer; AppleM2ScalerCSCDriver (IOSurfaceAccelerator) live on VIG1->LM2->PP2->[CDM0]->CTL1->WB2 with 16x64MB RW MDP SMMU slots, non-spinning WB2_DONE completion, 4K striping, async Mach callbacks, and permanent VIG1 isolation on DMA0 across sleep/fallback (DSP-06: 1125x2436->787x1705 4.8ms, 1080p 420v<->BGRA 7.2ms, 4K->1080p 7.3ms, vtdecode 75-78fps even under fallback); multi-layer DMA0 aux surface gate; MDP SMMU bank-2 stage-1 (DSP-01/06); brightness slider, Night Shift (DSPP PCC), Auto-Brightness (SEN-01), True Tone (TCS3701 colour channels to CoreBrightness; owner-confirmed 2026-12-01) |
| touch | works | Samsung sec_ts touch controller |
| gpu | works | Adreno 620; CoreAnimation and apps on native Metal (HakiosMetal), SweetMetal2/Turnip as the per-process fallback; interaction is GPU-bound on heavy (full-screen) frames: the wallpaper stack costs 9-11.5 ms of a frame (GPU-01); GPU-03: HM_CULL culls CA's dirty-rect fills under the wallpaper (v4 bench pages on-time 67 -> 75%, CC 55 -> 76%); GPU-05: HM_UBWC_MEMLESS compresses CA's memoryless attachment (home pass 6.9 -> 5.5 ms, pages 75 -> 78%); GPU-06: HM_VTMTS=0 (VideoToolbox supportsFeatureSet: NO, fixing App Switcher left-edge black line and cutting app-close max GPU 62 -> 20 ms) + kern.sweet_surf_coh=2 (fixing cold-launch snapshot race triangles; owner-confirmed 2026-12-02); DSP-01 done (2-layer MDP scanout; wallpaper stays in GPU-03); GPU-10: completion waiter at QOS_CLASS_USER_INTERACTIVE (529d602e: CC on-time 81.3 -> 83.6%, Settings 98.1 -> 98.8% / lost/s 26.8 -> 14.8 ms/s), upstream AIR/Metal backports (80dfcc2e, 22e6af71, d7170b7f, 46dae65a), and screen-off GPU OPP lock (kern.sweet_gpu_off_level=1: 625 -> 275 MHz LOW_SVS on sleep); GPU-11: real purgeable Metal memory (HM_PURGE=1 + immortal memory-pressure source), dynamic waiter priority (HM_WAITER_SCHED=follow: policy 2/prio 54 in backboardd, prio 47 in Maps), upstream backports (09c12530, 9fb61a08), globalized safe Metal switches (*:), Maps GMEM auto,128 + depth + RT_CACHE=64/IDLE_S=10 (0 OOM refusals, hitches 112 -> 77, p95 44.4 -> 33.3 ms); kern.sweet_gpu_dcvs=1 (floor 400) A/B-rejected (-4.6 pts CC); GPU-12: OOM volatile purge hook + HM_MEMLESS_LAZY=1 (zero-BO lazy memoryless textures: Maps allocs 6.8x lower, median GPU 11.7->6.4 ms, on-time 68.0%) + kern.sweet_gpu_dcvs=1 / floor=625 / kern.sweet_gpu_slumber=1 (14/14 GX+CX collapse cycles 0 errs, 295-298 ms wake, v4 pages 83.9% / stalls 134->11 / lost/s 348->247, open2 47.1->55.4%); GPU-08: HM_NONUNIFORM_TG=1 (true non-uniform compute dispatchThreads:threadsPerThreadgroup: via lazy NIR variant + supportsNonUniformThreadgroupSize; 408/408+216/216 host/e2e, mosaic 16/16, Adreno 620 13x7 PASS 0/91 bad, 0/165 OOB); opt-in HM_APPLE3/HM_QUAD_OPS/HM_GMEM_FBREAD A/B-rejected for default (open2 -16.6 pts, CI +15.8%); GPU-13: Texture::plan validation in lazy memoryless + HM_MSAA_FALLBACK for memoryless MSAA (Maps stencil refusals 21,765->0, 15.8 MB pool keeping 44.3 MB MSAA colour at 0 B) + RAM mask cache in knownControlMask/knownReadMask (eliminates 20-45 ms HM_SPEC NIR clone) + supportsSampleCount:/maxThreadgroupMemoryLength (Photos 0 refusals); Safari 95.8% on-time (49.0 ms/s lost), v4 open 90.6%, open2 73.0% (+17.6 pts), close 96.9%, settings 98.9%, pages p95 33.3 ms; GPU-14: integer air.render_target fb-fetch (air_to_nir.c + compiler.cpp lowerFbRead dest_type: Spotify Rive PLS 128+->0 refusals, 112 EC+HB pipelines ok) + HM_ZERO_UNBOUND (*:HM_ZERO_UNBOUND=1: Measure SceneKit 14-38->0 unbound-buffer refusals, CoreML mediaanalysisd optional buffers) + A620 W5/W8 colour-shader slowdown root-caused via hardware counters (HLSQ->SP_FS wave-launch serialization bubble at 1.04-1.57 waves vs 8.77 blended W9 / 13.6 textured W12; all A620 regs verified bit-exact with Mesa 25.0.7); GPU-16: kernel SG GPU pool fallback (IOMultiMemoryDescriptor per-chunk WC), FIFO fReuse[16], cap/reserve 320/128 MB, IOSurface seed bump on GPU writes (SweetSurfaceCoh) + sweetsurf10=1 extended to Safari/WebKit.GPU ('w30r'/'b3a8' -> 1-plane 'BGRA'), removed Safari HM_CA_B3A8=0 regression, HakiosMetal xrDecoded_.clear() + xrPublish + HM_YCBCR_SYNC=3 + 96 MB decoded-copy LRU + un-gated low-pool cacheDrop/heapTrim + 5 s XPC idle purge + dc cvac on IOSurface replace (Safari+YouTube+Photos+Camera+Maps 0 refusals, WebKit.GPU 172->23 MB, backboardd 385->106 MB) |
| video | works | Venus H.264/HEVC hardware decode and VideoToolbox encode in XNU (SweetVenus, KMV-01; vtvenus.dylib/vtvenc.dylib, zero-copy decode MED-03; venusd retired under kern.sweet_venus_kernel=1) |
| cpu | works | cpufreq with readback and a DVFS governor; idle wakeup gates (PWR-01) |
| thermal | works | TSENS temperature readout and caps |
| storage | works | HFS+ root on userdata (journaled, 109 GiB), Files > On My iPhone and iPhone Storage |
| backlight | works | panel brightness in nits for CoreBrightness |
| torch | works | camera flash LED as the torch, Control Center button; UI state sync: SEN-04 |
| haptics | works | TI DRV2624 on QUP I2C SE3 |
| audio | works | speakers (two CS35L41 amps, MED-06 tuned: -6 dB below, 0 dB pre-gain, HPF off, top Surface -12 dB balance; opt-in Halo DSP via kern.sweet_amp_dsp) and microphones through the ADSP (RedwoodAudio.driver, FastRPC) |
| usb | works | USB networking (CDC Ethernet) and the live kernel log |
| wifi | works | WCN3990 in the kernel; Settings > Wi-Fi scans, joins and reports RSSI; scan stall, firmware reset and 5 GHz fixed (NET-02) |
| gps | works | GNSS in the kernel driven by locationd: 1 Hz 3D fixes, the Maps blue dot (LOC-01), XTRA auto-refresh (LOC-02) |
| biometrics | works | Touch ID unlock and matching (fpc + sweetfpcd bridged to biometrickitd) |
| power | partial | RPMh sleep/wake vote sets (PWR-02), OLED sleep blank, IRQ/idle backoff; no deep AP sleep yet; screen-off drain measured (PWR-03); screen-off GPU GMU slumber + GX/CX collapse (GPU-10/GPU-12: kern.sweet_gpu_off_level=1 + dcvs=1/floor=625/slumber=1: cx=0 gx=0 on sleep, 296 ms wake) |
| camera | partial | back IMX363 (12 MP stills, 1080p60 video) and front IMX355 through RedwoodAudio.driver; 4K30 records at ~14 fps (MED-01), Time-lapse crash loop (MED-02); needs fw/camera-<sensor>.tab from tools/redfin-camtab.py |
| bluetooth | partial | WCN3998 in the kernel; scan, pairing and A2DP headphone audio work; safe refusal + chip recovery during calls (TEL-06a); HFP call audio not yet (TEL-06b) |
| cellular | partial | unmodified Apple CommCenter (CS_VALID=1, real ABM BHI/Sahara boot, TEL-12) + kernel QMI router and MPSS/IPA/QRTR: native SIM PIN, registration, signal bars + 4G status bar indicator (TEL-03/TEL-13), SMS, voice calls with two-way audio, LTE data, Visual Voicemail; the data activation retry storm (TEL-11); no MMS (TEL-07), 5G NR untested |
| sensors | partial | accelerometer, barometer, proximity, ambient light, orientation and auto-rotate; gyroscope and compass waiting for the owner's rotation check (LOC-03); proximity during calls (TEL-05) |
| battery | partial | charge level is an estimate (SDAM-seeded coulomb count + voltage); not calibrated |
| charging | partial | charges while iOS runs, up to 900 mA on USB 3 ports; detection and fast charge: PWR-04 |
| nfc | partial | nfcd reaches "Hardware available"; never tested with a tag; long writes limited to 8 bytes (NET-01) |
| appstore | partial | on-device Apple ID sign-in + Settings banner (STR-04, STR-10) and SweetStore + ipatool + sweetipa/sweetfpdecrypt/sweetadhocsign/ipainstall pipeline through stock installd (STR-06, STR-07, STR-08, STR-11, STR-12: Spotify, VLC, X, Google Maps verified on-device with preserved teamOffset and iTunesMetadata.plist); native AppStore.app browse apiToken blocked on A11 key_id 0xbb8 Mescal (STR-03), App Attest apps fail DCErrorInvalidKey without SEP (STR-08) |
| keychain | missing | no SEP/Titan M hardware keychain (stub keystore), no FairPlay DRM; Apple Pay out of scope |
