# Learnings: display

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn display --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-05 16:17 · DSP-02/gemini · rdsp02d (218D689C) · observed
SM7250 DMA0/DMA1 Source Split 1:1 scanout (DSP-02): TOP dynamic clocks (0x12ac/0x12b4/0x12bc bits 11:8=0xc) and SMMU SMR3 are already enabled by ABL; copy 5 QoS LUT regs (+0x60/+0x64/+0x74/+0x78/+0xf4) from VIG0 before first use, stage via CTL_LAYER bits 20:18 (DMA0) / 23:21 (DMA1), flush via BIT(11)/BIT(12), skip QSEED regs for p>=2. Auto-enabled (kern.sweet_mdp_layers |= 8) when sweetfb_native=1 (sweetfbx |= 0x200), freeing both VIG0 and VIG1 scalers.
Evidence: rdsp02c/rdsp02d klog: dma1 204/99/144 + dma2 110/110 (Camera/Photos), CTL0 0x01080000, 0 UBWC err, VIG0+VIG1 free (merge 90e2022b)

### L2 · 2026-12-05 16:51 · DSP-04/claude · rdsp02d (218D689C) · observed
SM7250 MDP destination scalers DS0/DS1 (dtsi qcom,sde-has-dest-scaler; top 0x0ae61000, blocks +0x800/+0x1000) are clocked and readable under ABL but off (DS_TOP OP_MODE 0); each is a QSEED3LITE v0x3000 block with the same register layout as VIG+0xa00. Reading them via /dev/pmem is safe with the display on.
Evidence: rdsp02d 218D689C 2026-12-05: DS_TOP+0x10=0x10000000, DS0/DS1+0x0=0x3000, phone healthy after (logs/ds-probe-1205)

### L3 · 2026-12-05 17:00 · DSP-04/claude · rdsp02d (218D689C) · observed
SM7250 dest scalers DS0/DS1 downscale the LM output: DS_TOP(0x0ae61000) op=3, per-DS QSEED3LITE at 0x0ae61800/0x0ae62000 (same regs as VIG+0xa00; QS_OP_MODE bit 31 read-only, write 0xe1030001 -> 0x61030001), LM OUT_SIZE = canvas half, CTL0 flush LM0|LM1|CTL (0x200c0) latches DS changes; a source-split DMA pipe staged on both LMs follows the LM width as the right-mixer offset. 562x2436 -> 540x2340 per LM worked live.
Evidence: rdsp02d 218D689C 2026-12-05 poke test, owner saw shrink+border, no seam; klog dropped 0 ubwc err 0

### L4 · 2026-12-05 21:23 · DSP-05/gemini · rdsp05d (60B407F9) · observed
IOMFBDisplay on iOS 16.7.16 only has a single detached-layer slot (+0x4a8), capping normal UI at 2 SwapSetLayer layers even though _kern_SwapSetLayer accepts 3; DMA2 is still wired on CTL_LAYER_EXT2 bits 3:0 (flush BIT(24)) for any 3-layer case.
Evidence: QuartzCore IOMFBDisplay::detach_layer @0x18830efd0 + rdsp05b 458 DMA2 UBWC frames

### L5 · 2026-12-05 21:23 · DSP-05/gemini · rdsp05d (60B407F9) · observed
SM7250 M2Scaler writeback path VIG1->LM2->PP2->CTL1->WB2 (+CDM0 at 0x0ae7a200 for RGB->NV12) works independently of panel CTL0 (~0.27ms HW for 64->32 BGRA, NV12->BGRA CSC_10BIT, and BGRA->NV12 CDM0). Note: CDM0 ends at 0x0ae7a428 (len 0x228); reading past it triggers an AXI reset. For a future IOKit driver, sweet_vmmu dynamic slots need RW PTEs (currently VM_PTE_RO) and WB_DST_FORMAT needs BIT(14) for opaque XRGB alpha.
Evidence: rdsp05d p mdp wb T1/T2/T3 pixel-exact

### L6 · 2026-12-05 23:31 · DSP-06/gemini · rdsp06g (E155B2F2) · observed
SM7250 DPU 6.2 CDM0 ON->OFF on CTL1 requires flushing CTL_CDM_FLUSH=1 + CTL_FLUSH BIT(26) when clearing CTL_CDM_ACTIVE=0; otherwise CDM0 stays shadow-active while CDM_MUX=0xf deadlocks WB2_DONE on subsequent non-YUV frames
Evidence: rdsp06d/rdsp06f klog + rdsp06g 159/159 HW frames to=0 across p mdp wb <-> m2test transitions

### L7 · 2026-12-05 23:31 · DSP-06/gemini · rdsp06g (E155B2F2) · observed
IOSurfaceAccelerator TransformSurfaceData (sel 1, 0x170B): +0x08..0x1f is {callback, refCon1, refCon2} delivered via sendAsyncResult64(arg0=refCon2); +0x28..0x47 are 4x uint64 16.16 srcRect; +0x20 options has bit0=FlipV, bit1=FlipH, bit2=RotCW90, bit30=ZeroFill (border zero-fill outside dstRect, NOT skip-copy); IOSurfaceAcceleratorCapabilitiesDict entries must all be OSNumber (64-bit)
Evidence: iOS 16.7.16 IOSurfaceAccelerator/VideoToolbox/AppleJPEG/QuartzCore disasm + verified live on rdsp06g

### L8 · 2026-12-06 14:05 · DSP-07/antigravity · rtr-0007 (3B9F4BAA) · observed
SM7250 DPU 6.2 Source Split + DS0/DS1 requires symmetric LM0==LM1 widths (563x2436 each): setting asymmetric LM0=562 | LM1=563 (dsphase=1) permanently wedges CTL0/INTF1 (CTL0 flush stuck at 0x800/0x10278c0, intf1 frames +0 even across sleep/wake) until reboot.
Evidence: rtr-0006 (30D21C14) 2026-12-06: p mdp dsphase 1 hung CTL0 immediately; guarded dsphase=1 refusal on rtr-0007 (3B9F4BAA)

### L9 · 2026-12-06 14:05 · DSP-07/antigravity · rtr-0007 (3B9F4BAA) · observed
iOS 16.7 IOSurfaceSetValue(s, kIOSurfaceYCbCrMatrix, ...) routes via IOSurfaceRootUserClient sel 0x1b (SetBulkAttachments, 0x88 struct: +0x3a u8 CICP matrix 1=BT.709/6=BT.601/7=240M/9=BT.2020, +0x78 u64 changedMask bit 5 0x20, +0x80 u32 id) -> shared state page +0x6a (0x30+0x3a), read back by IOSurfaceCopyValue.
Evidence: iOS 16.7 DSC IOSurface _sniffYCbCrMatrixKeyToStruct/_IOSurfaceClientSetBulkAttachments + round-trip verified live on rtr-0007 (3B9F4BAA)

### L10 · 2026-12-06 18:06 · DSP-08/antigravity · rtr-0009 (4C0FD015) · observed
QuartzCore CA_HEARTBEAT_RATE=90 is redundant once AppleCLCD publishes IOMFBDisplayRefresh.displayMinRefreshInterval (1321 default on), but CA_FORCE_TIMER=1 is mandatory on A11/D22AP: ___CADeviceUseVBL_block_invoke (0x18836d0e4) only enables kernel VBL vsync notifications for ChipID A8-A10 (0x18856e5c0, A11 0x8015 excluded), so CA_FORCE_TIMER=1 is what enables IOMobileFramebufferGetVSyncRunLoopSource.
Evidence: iOS 16.7.16 QuartzCore disasm (0x1882dc324, 0x18836d0e4, 0x1882d9f10); live rtr-0009 (4C0FD015) boot with dsp08/launchd.plist (CA_FORCE_TIMER=1 only): CADisplay heartbeatRate 90.00 Hz, v4 fpsbench dsp08-base vs dsp08-nohb2 neutral/better (pages 80.1->83.1%, settings 97.8->97.6%)

### L11 · 2026-12-06 18:06 · DSP-08/antigravity · rtr-0009 (4C0FD015) · observed
D22AP (iPhone X) QuartzCore and UIKitCore hard-gate ProMotion/VRR and frame-rate arbitration on MobileGestalt, not IOMFB/ADT: CADeviceSupportsAPT (0x1884caf54) checks MGGetBoolAnswer(GdXjx1ix_ZYvN9Gg8iSf68A), gating AppleDisplay supports_vrr (0x1883ae700), displayRefreshStepMachTime (zeroed at 0x1883adfc8), digital mode isVRR (0x188536028), and enable_frame_rate_features (0x18834984c); UIKitCore _UIUpdateCycleEnabled/_UIVariableFrameDurationEnabled (0x1899a4004) check MGIsDeviceOneOfType SHA-1 lists (0x1899a44e0/0x1899a45e0). UIScreen.maximumFramesPerSecond is already 90 natively, but explicit 60 fps CADisplayLink requests quantize via CAFrameRateToFrameInterval (0x1882e5038) to interval 2 (45 Hz), so SweetFPS.m remains needed for apps alongside SweetSB.m.
Evidence: iOS 16.7.16 DSC disasm (QuartzCore, UIKitCore, FrontBoardServices) + unmodified arm64 probe on rtr-0009 (DYLD_INSERT_LIBRARIES=null): UIScreen.maximumFramesPerSecond=90, {48,120,0}->90 fps, prefFPS=60 & {60,120,60}->fi=2 actualFPS=45

### L12 · 2026-12-06 19:01 · DSP-09/antigravity · rdsp09a (FC9F3A5D) · observed
SM7250 DPU 6.2 DMA2 physically implements SmartDMA TIME_MX multirect (REC0/REC1, despite upstream sc7180 NO_SDMA): REC0 uses SRC0 (+0x14) & YSTRIDE0[15:0], REC1 uses SRC1 (+0x18), YSTRIDE0[31:16], REC1 geometry/format/unpack/op_mode at +0x160..+0x17c, MULTIRECT_OPMODE (+0x170) = 0x7, staged on CTL_LAYER_EXT2 bits 3:0 (REC0) and 19:16 (REC1) at distinct LM stages (st, st+1) with BLEND3 (+0x68/+0x6c). Allocating a reusable 2 MB WC block from sweet_gpu_pool_alloc() below 4 GB gives a permanent 32-bit identity-mapped IOVA in CB2 for zero-CPU HW rounded corners on UBWC/linear/NV12/2-layer frames.
Evidence: rdsp09a (FC9F3A5D): p scanout corners 1 -> pa=0xd3c90000, CTL0_EXT2=0x00040003, 0ae29160..17c live, corners 0 (avg 0 us) hw 73+/563+/728+/101+ across 375/320/360/390 pt, 0 drops, 0 UBWC/SMMU errs; mdp-layers.py decodes dma2 + dma2_rec1

### L13 · 2026-12-06 19:01 · DSP-09/antigravity · rdsp09a (FC9F3A5D) · observed
SM7250 VIG0 scans out 10-bit P010 ('x420'/'xf20') directly with SSPP_FMT_P010=0x0194d23f (10-bit 2-plane 4:2:0 unpacked MSB-aligned, UNPACK_ALIGN_MSB BIT(18)), SSPP_UNPACK_P010=0x00000201, and BT.2020 CSC_10BIT (limited 0254/035b/1fa0/1eb3/0449, full 0200/02f3/1fac/1edb/03c3). iOS 16.7 IOSurface SetBulkAttachments (sel 0x1b, 0x88 struct) carries CICP ColorPrimaries at +0x3b (mask bit 6 0x40), TransferFunction at +0x3c (bit 7 0x80), and EDRFactor at +0x5c (8 B, bit 13 0x2000), mirrored to shared state page +0x30+off. Panel S6E3HC2 DSC initialized by ABL is 8 bpc (0x0ae81004=0x002880ca) and SweetVenus currently rejects HEVC Main10 (8-bit NV12 only).
Evidence: rdsp09a (FC9F3A5D): dsp09_test x420/xf20 1280x720 (90/90 frames vig_p010, live VIG0 0x0194d23f + BT.2020 CSC_10BIT regs, CICP metadata roundtrip) + 4K 3840x2160 x420 CPU fallback 0 drops

### L14 · 2026-12-06 19:01 · DSP-09/antigravity · rdsp09a (FC9F3A5D) · observed
iOS 16.7 Settings -> Display & Brightness -> Display Zoom is hard-gated off on D22AP (iPhone X) by MobileGestalt key ILaGO+KV5JAOq7Q5GEwbWQ (None in cache, checked by -[UIDevice sf_deviceSupportsDisplayZoom] 0x1e78208ec and DBSDisplayZoomConfigurationController 0x201289e04). AppleCLCD supports dynamic logical canvas sizes via Apple's native _IOMobileFramebufferSetCanvasSize (sel 53), p canvas, and sweetfb_canvas (320 pt 960x2080 DS upscale, 360 pt 1080x2340 DS 1:1 bypass, 375 pt 1125x2436 default, 390 pt 1170x2532 DS downscale) with symmetric LM0==LM1=(w+1)>>1 and SWEET_SCAN_SLOT_LEN_UBWC=0xc00000 (slot 0 ends 2 MB below 0xa2200000 backlight packet).
Evidence: iOS 16.7.16 DSC disasm + rdsp09a (FC9F3A5D): live switches 390/320/360/375 pt (LM0=LM1 585/480/540/563, DS_TOP=0 on 360 pt, UBWC slots 0-2 active in all 4 modes, hw-corners rebuilt in place, 0 drops)

### L15 · 2026-12-06 23:47 · DSP-10/antigravity · rdsp10a (3DDB106E) · observed
Pixel 5 S6E3HC2 panel is 8-bpc-only DSC 1.1 (all 3 redbull panel DTSIs: qcom,mdss-dsi-bpp=<24>, dsc-bpc=<8>, dsc-bpp=<8>, 540x65 slices; live DSC0/1 0x0ae81004=0x002880ca input_10_bits=0). SM7250 DPU 6.2 PP0/PP1 spatial 10->8-bit dither sits at MDP_PP(n)+0x30e0 (0x0ae740e0 / 0x0ae748e0, NOT +0xe00: reading 0x0ae71e00 or touching PP_DITHER while display is asleep triggers an AXI bus reset). sde_hw_pingpong.c v1.0 maps 8-bit c0..c3 via dither_depth_map[8]=3 -> PP_DITHER_BITDEPTH=0xff with hardware reset 4x4 Bayer matrix 0x5d7f/0x91b3/0x6e4c/a280; wired auto-on for P010 scanout + p mdp dither 0|1|2 + boot-arg sweetdither.
Evidence: rdsp10a (3DDB106E) + LineageOS redbull lito-sde.dtsi / dsi-panel-s6e3hc2-dsc-1080p-cmd.dtsi / sde_hw_pingpong.c; p mdp dither 1 -> PP0/PP1 en=1 depth=ff mat=5d7f/91b3/6e4c/a280, 0 faults, 0 drops

### L16 · 2026-12-06 23:47 · DSP-10/antigravity · rdsp10a (3DDB106E) · observed
SM7250 Venus (IRIS1 VIDEO.IR.1.2-00068-PROD-2) natively supports 10-bit HEVC Main10 decode in split-OPB mode: DPB (SV_B_OUTPUT) = HFI_COLOR_FORMAT_YUV420_TP10_UBWC (0xc002), OPB (SV_B_OUTPUT2) = HFI_COLOR_FORMAT_P010 (0x4003), SV_P_BITDEPTH (0x1003007) = VIDC_BITDEPTH_10 (0x20002), OPB layout ystride=ALIGN(w*2,128), yscan=ALIGN(h,32). Hardware writes standard MSB-aligned 10-bit P010 (bits [15:6], low6==0) directly into iOS 'x420'/'xf20' IOSurfaces for zero-copy VIG0 P010 BT.2020 CSC_10BIT scanout. ExampleIPB.videodecoder (vtvenus.dylib) must register VTSupportedProfileArray=[1,2] for VideoToolbox to route HEVC Main10.
Evidence: rdsp10a (3DDB106E) + vtvenus 3d67f4fe: bit-exact CRC match vs Apple SW on ITU-T FATE Main10 (DBLK_A 8/8, WPP_A 48/48) & 1280x720 HDR10+ (5481ddc6), 256/256 WP_A remote mediaserverd, 0 SMMU faults, 0 drops; 300/300 H.264 1080p encode + 30/30 8-bit HEVC no regressions

### L17 · 2026-12-07 11:44 · DSP-12/antigravity · rdsp12a (525CD3C2) · observed
SweetSurface SetBulkAttachments must copy all 15 bitmask fields (bits 0..14 incl. MasteringDisplayColorVolume +0x40 and ContentLightLevelInfo +0x58) and set sharedState+0x28=1 so IOSurfaceClientCopyAllValues returns non-NULL in CA::HDRProcessorInternal::tonemap_surface_internal.
Evidence: DSP-12 commit e39fac8b (rdsp12a): fixed backboardd SIGSEGV at 0x0 in CFDictionaryGetValue during HDR10 playback

### L18 · 2026-12-07 11:44 · DSP-12/antigravity · rdsp12a (525CD3C2) · observed
On iOS 16.7.16, QuartzCore ships native edr_scale_lph/edr_scale_lpf; substituting inplace_copy_lph via hm_stand_ins='always' mismatches std_vert0_lph varyings and crashes backboardd.
Evidence: DSP-12 commit 3295b3d7 (plugin.py): switching hm_stand_ins always->'' fixed backboardd crash on HDR compositing

### L19 · 2026-12-07 11:44 · DSP-12/antigravity · rdsp12a (525CD3C2) · observed
HDRProcessing.framework hdr10_packed420_cif10 samples MTLPixelFormatRGB10_420_2P (543) as (R=Cr, G=Y, B=Cb), swizzles <g,b,r> internally, and multiplies unorm by 4096.0 (0xH6C00), so an RGBA16Unorm (110) shadow populated with raw MSB-aligned P010 (val & 0xFFC0u) in (Cr, Y, Cb, 0xFFFF) gives exact HDR10 colors.
Evidence: DSP-12 commit 3295b3d7: disassembled HDRProcessing.framework/default.metallib hdr10_packed420_cif10 + live screengrab color match vs SW

### L20 · 2026-12-07 11:44 · DSP-12/antigravity · rdsp12a (525CD3C2) · observed
mediaserverd trips a 9 s SIGKILL watchdog (exit reason ns=2 code=9) if a second concurrent vtvenus session (e.g. QuickLook scrubber / FigAssetImageGeneratorServer) returns ERR_NOT_NOW on DecodeFrame; an atomic hw_slot_busy check returning ERR_NO_DECODER (-12906) from create_instance/dec_start_session lets VideoToolbox fall back cleanly to Apple SW HEVC Main10 while keeping HW Venus active.
Evidence: DSP-12 commit 3295b3d7 (vtvenus.c): isolated via venus-off + no-play QuickLook; fixed -> 18-22+ s zero-crash Files/QuickLook HDR10 playback + 74.6 fps vtdecode

### L21 · 2026-12-07 13:49 · DSP-13/owner · rdsp13a (1BD0A572) · observed
CA::HDRProcessorInternal outputs a 'w30r' (0x77333072, BGR10_XR: [9:0]=B [19:10]=G [29:20]=R, 0.0=384 1.0=894) IOSurface as layer 0; SweetFramebuffer must accept 'w30r' on VIG0 (SSPP_FMT_XRGB2101010=0x000276ff, SSPP_UNPACK=0x03020001, VIG_CSC_10BIT op_mode=1 RGB->RGB affine PRE_CLAMP=[384,894], PRE_BIAS=-384, M=diag(0x0403), POST_CLAMP=[0,1023], auto PP_DITHER) and in fallback paths, or every HDR swap hits not-fitted and freezes the physical display while CARenderServer screenshots still look normal.
Evidence: DSP-13 rdsp13a (1BD0A572): fixed not-fitted 143->0; live 286/286 1L and 100/100 2L mix direct VIG0 scanout, 0 dropped, 0 failed

### L22 · 2026-12-07 13:49 · DSP-13/owner · rdsp13a (1BD0A572) · observed
HakiosMetal CommandBuffer::dispatchAny must also substitute t->ycbcrDecoded() textures into ycLate_ (just like draw) so compute shaders like HDRProcessing hdr10_packed420_cif10 can use HM_YCBCR=native GPU decode (p010_decode.ll) instead of CPU shadow copies.
Evidence: DSP-13 HakiosMetal 2587b2248a: 600 GPU decodes / 10.0 s (60 fps), pool steady 104 MB, FIQCA displayed 71/377 -> 342/359, swap->latch 62->15.8 ms

### L23 · 2026-12-10 01:06 · MED-08/mcp · rtr-0023 (4D4FF9BA) · observed
With IOSurfaceAcceleratorCapabilitiesHDR=0 on AppleM2ScalerCSCDriver, VTPixelTransferSession already runs its own PQ/HLG->SDR tone-mapping pass after SweetM2Scaler converts P010->BGRA; SweetM2Scaler must perform linear YCbCr->RGB CSC only (VIG1 M2_FMT_P010 + CSC_2020_LIM, or 10-bit m2_yuv10_to_rgb8 CPU fallback) and must use 16-bit plane paths for P010->P010 so x420 copies do not truncate to 8-bit/half-width.
Evidence: MED-08 rtr-0022/rtr-0023 (task/GPU-23@df1eb771): vt_xfer_probe2/3 proved VTPixelTransferSession maps PQ BGRA 36/71/88/93 -> 2c/90/ce/e5 (1,1,1) cleanly; removing SweetM2Scaler PQ LUT fixed double tone-mapping on TearsOfSteel-720p-HDR10.mp4 (matching SDR skin tones) and Jellyfin-1080p-HDR10.mp4 (538dff..bb63fc exact on VIG1 HW ~1.5 ms, err=0, smmu_flt=0), and 16-bit P010->P010 fixed full-width x420 AVAssetReader output.

### L24 · 2026-12-11 10:18 · PWR-12/claude · rpw12a (5B57F542) · observed
CA (backboardd vsync_callback a2) takes the IOMFB vsync host time as mach_continuous_time and converts it with the continuous-absolute offset sampled at display wake. A mach_absolute_time stamp is right only until the first AP system sleep; after it every animation ends late by the time slept (stale or half-rotated frames, blank app launches) until reboot. Fixed by PWR-12 kern.sweet_vsync_cont 1.
Evidence: rtr-0059 Mode 1: rotation right only 41-44 s later (logs/shots m3t*); rpw12a A/B on one post-sleep boot: ab0r3/ab0r1 stale with 0, ab1r3/ab1r1 right with 1

### L25 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
Owner decision 2026-12-12: the canvas stays at 375 pt (1125x2436, DS0/DS1 downscale to the 1080x2340 panel). It keeps Apple's native scaling and everything renders correctly. Do not propose 360 pt (1:1) as a performance lever; look for savings elsewhere.
Evidence: owner, GPU-30 session 2026-12-12; tasks/GPU-30.md 'Owner decisions'

### L26 · 2026-12-12 01:15 · HK-09/claude · rgpu30a (FEDA2604) · observed
pa wake rc 1 usually means the screen really is stuck, not a pa bug: it fails when kern.sweet_fb_frames does not move within 3 s after the wake swipe and a power off/on. Before retrying, check whether backboardd draws at all: the 5 s 'SWEET GPU: 5s: N submits' lines (normally 60-300 while interacting; 1-9 = render thread stalled) and HakiosMetal 'left out' / specialise lines. Awake, right after sweetctl render (15 s quiet wait) and from sleep it passes (11-25 s).
Evidence: journal 2026-12-10..12: 22 of 141 wakes rc 1, all right after a boot, render restart or overlay; GPU-30's 9 (12-11 23:34-23:55) fall in HM_SPEC_ASYNC stalls: klog-1797016664 / -1797029344 show 1-9 submits per 5 s then; 2026-12-12 00:58 repro on rgpu30a: awake 11 s, after render 25 s, from sleep 11 s, all rc 0

### L27 · 2026-12-14 03:07 · DSP-17/antigravity · rtr-0070 (8AB472D3) · observed
Sleep/wake display glitches had 3 linked causes in SweetFramebuffer: (1) RequestPowerChange(0) called sweet_scan_leave() before DCS 0x28 blanking, switching DMA0 onto stale scan_buf (buf 1, untouched by vsyncFired which fades fPixels/buf 0) while panel was still lit for ~31 ms; (2) RequestPowerChange(1) set fDirty=true on stale fPending (not updated during direct scanout, often hundreds/thousands of swaps old referencing a CA slot holding the pre-sleep app) and blitted it after ~300 ms GPU wake; (3) sleepBlankSend(false) blindly slept 34 ms and sent DCS 0x29 before the first fresh wake frame latched. Fix: synchronously send DCS 0x28 + 10 ms + 0x51 0 (with interruptible blLoop pacing) before sweet_scan_leave(), zero fPixels + reset scan_buf=0 while blanked, never resurrect stale fPending on wake, and hold DCS 0x29 until the first fresh wake frame latches on MDP + 1 INTF1 frame transfers to panel GRAM (700 ms safety timeout, abortable on re-lock).
Evidence: 1000062056.mp4 (116 frames) + rtr-0069 klog (1839.588..1840.989) vs rtr-0070 (task/DSP-17@a4bd31b6) verified across 8 sleep/wake cycles (GPU awake 133 ms, GPU slumber 328-339 ms, sleep_blank=3 DCS 0x10/0x11 218 ms): 0 stale fPending presents, 0 NO DMA DONE, 0 timeouts, DCS 0x28 always before restore-dma0 and scanout ssplit1 always before DCS 0x29
