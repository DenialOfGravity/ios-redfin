# Learnings: camera

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn camera --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-08 01:39 · MED-04b/antigravity · rmed04b (002FFAF1) · observed
Titan 175 ICP A5 runs cleanly from on-demand XNU wired kernel pages (sweet_vmmu_alloc_kbuf) mapped into an Apps-SMMU translating bank with AP=00 privileged-only fw PTEs at IOVA 0 and 0 carve-outs, while sharing Titan top/PLL0/slow_ahb/camnoc_axi/cpas_ahb/GCC AXI and SMMU bank allocation concurrently with Camera IFE via sweet_cam_common_get/put + sweet_cam_smmu_lock.
Evidence: MED-04b rmed04b (f9d11bd9a2, 2026-12-08): 35 ms boot probe + 17-18 ms repeat probes, GIC SPI 463 INTID 495 irqs=3-4, CB10/CB11 concurrent IFE+ICP, 0 SMMU faults, 0 B idle RAM.

### L2 · 2026-12-08 01:59 · MED-04c/antigravity · rmed04c (39D3B30B) · observed
Titan 175 IPE M2 runs in-kernel via sweet_icp.c multi-chunk 4 KB SMMU IO-region mapping + shbuf MEM_MAP (0xe) + ASYNC_INDIRECT + on-device C11 striping generator (1700-redfin-icp-ipe-m2.patch via __has_include): 9-10 ms per 1080p frame (single or dual DISPLAY+VIDEO), 0/3110400 diff against round(in/4) when IQ modules are bypassed (8-bit LSB-in -> 10-bit pipeline -> top-8-bit out; M3 CDM rescale/IQ program needed for 1:1 8-bit).
Evidence: MED-04c rmed04c (854acbe792 + ec7126b1a5, 2026-12-08): copy 9-11 ms 0/3110400 diff, half 10 ms sad 0.00, dual 9-10 ms 0 diff/sad 0.00, concurrent with 76-frame 12 MP IFE capture, 0 SMMU faults.

### L3 · 2026-12-09 08:27 · SEN-04/gemini · rsv05c (68A93C14) · observed
FigFlashlight caches its internal level ([derived+0x18]) and short-circuits SetLevel if newLevel == currentLevel; posting kFigFlashlightNotification_Level=0 directly to CMNotificationCenter updates AVFlashlight/Control Center but leaves FigFlashlight stuck so re-enabling at the same level no-ops and PowerOff/sleep-prevention stay active. Calling CMBaseObjectGetVTable(fl)->derived->SetLevel(fl, 0.0f) (offset +0x28) updates internal state, releases sleep prevention, and posts the level-0 notification cleanly.
Evidence: SEN-04 (588253a6db): CMCapture _flashlight_SetLevel/_flashlight_setLevelInternal/_flashlight_PowerOff disassembly + live AVFlashlight probe before/after on rsv05c

### L4 · 2026-12-09 19:39 · MED-02/gemini · rtr-0014 (CD376B41) · observed
Time-lapse mode requires three camera stream behaviours plus system-wide VT encode: (1) advertise ISPMotionDataEnabled in SupportedPropertiesDictionary so CMCapture sets ISPMotionData=YES and BWMotionAttachmentsNode gets motionAttachmentsSource=1 instead of 0 (which aborts FigCaptureStillImageSinkPipeline with Output can't be nil); (2) mark AE stable when clamped at exposure/gain limits and echo ManualFocusCommandID in frame metadata (treating FocusPosition=INT_MAX as AVCaptureLensPositionCurrent) so CAMTimelapseController's lockFocusAtLensPosition completion fires; (3) export ExampleIPBEncoderRegister from vtvenc.dylib installed at /System/Library/VideoEncoders/ExampleIPB.videoencoder so nebulad can H.264-encode time-lapse frames via SweetVenus.
Evidence: MED-02 (0bcf6a9d, builds/userland/task_MED-01-6378535559): CMCapture/CameraUI/VideoToolbox dyld_shared_cache disassembly + 32 s live time-lapse -> IMG_0328.MOV (5.57 MB, avc1 1920x1080 30 fps, plays via avplay, 0 crashes)

### L5 · 2026-12-10 10:22 · KMV-11/pi · rtr-0049 (CAC565C8) · observed
IMX363 res8 (2016x1512) emits 5040 bytes/frame (2 lines x 2520 B) on MIPI CSI-2 VC=0 DT=0x12 (embedded 8-bit non-image data) and 0 bytes on VC=0 DT=0x30..0x37. CSID RDI1 sniffer (kern.sweet_cam_pdaf_dt / kern.sweet_cam_pdaf) captures RDI1 byte counts live without disturbing RDI0/IFE.
Evidence: KMV-11 2026-12-10 rtr-0049 (CAC565C8): poke c 21 0 8 sweep on CSID RDI1: dt=0x30..0x37 -> bytes=0/0 irq=0x9338; dt=0x12 -> bytes=5040/5040 irq=0x1ff8 (exact 2 lines of 2016 RAW10 = 2520 B/line).
