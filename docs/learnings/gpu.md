# Learnings: gpu

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn gpu --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-04 22:15 · GPU-11/antigravity · rgpu10a (E2610C69) · observed
Maps allocates a 42.2 MB MSAA render target every frame; Maps:HM_RT_CACHE=24 cannot fit it and thrashes the kernel GPU pool (~1.5 GB/s) until ENOMEM (141 refused textures/copies). Maps:HM_RT_CACHE=64 + HM_RT_CACHE_IDLE_S=10 + HM_GMEM=auto,128 + HM_GMEM_DEPTH=1 eliminates all OOM refusals and cuts hitches 112->77 and p95 44.4->33.3 ms.
Evidence: GPU-11 klog pool trace + warm/cold Maps kernel pacing dumps on rgpu10a

### L2 · 2026-12-04 22:15 · GPU-11/antigravity · rgpu10a (E2610C69) · observed
Promoting proven safe HakiosMetal switches globally (*:HM_CULL=2, HM_DEADFILL=2, HM_PLUG_FAST=1, HM_DRAW_SKIP=all, HM_NOUC=1, HM_XR_REUSE=1, HM_GMEM=auto, HM_MEMLESS=1, HM_UBWC_MEMLESS=1) and disabling HM_CA_B3A8=0 in WebKit.GPU/WebContent/MobileSafari raised native HakiosMetal Safari pacing from 82.7% to 90.9% on-time (lost/s 179.3->111.7, gpu>vs 25.0%->13.9%).
Evidence: GPU-11 Safari kernel pacing dumps on rgpu10a

### L3 · 2026-12-04 22:15 · GPU-11/antigravity · rgpu10a (E2610C69) · observed
kern.sweet_gpu_dcvs=1 (floor 400 MHz, boost 1000 ms) regresses CC on-time by 4.2-4.6 pts (84.0%->79.8% cold boot; 83.3%->78.7% post-respring, v2 272->351) and open by 3.2 pts (86.6%->83.4%) because gestures >1s apart start at 400 MHz during the ramp to 625 MHz. Keep dcvs=0; kern.sweet_gpu_off_level=1 already power-gates idle GX (275 MHz on sleep) with zero ramp penalty.
Evidence: GPU-11 3x A/B fpsbench gpu11-dcvs1 + gpu11-dcvs1-pr vs gpu11-p54 + SWEET GPU DCVS 5s klog

### L4 · 2026-12-04 23:57 · GPU-12/antigravity · rtel12d (8B44402C) · observed
GPU-07 Phase 1 NO-GO: registering AppleM2ScalerCSCDriver globally is unsafe for partial offload because VideoToolbox unconditionally registers 19+ baseline format pairs on Create and neither VT nor AppleJPEG falls back to NEON on TransformSurface error; A620 has only single FIFO RB0 (no preemption) and SM7250 VIG0/VIG1 are occupied by DSP-01.
Evidence: iOS 16.7.16 DSC disassembly + kernelcache + sweet_a6xx.c + SweetFramebuffer.cpp (tasks/GPU-07.md)

### L5 · 2026-12-04 23:57 · GPU-12/antigravity · rtel12d (8B44402C) · observed
GPU-08 Phase 1 audit: global Apple4+ breaks QuartzCore and CoreImage (_CIMetalDeviceGetFeatures reads supportsFamily:1004 directly and emits unimplemented tile shaders/imageblocks + Tier2 RW textures); HM_XR10=1 blows the 11.1 ms 90 Hz budget (uncompressed 8 Bpp RGBA16Float + 3.84 ms xr_encode). Safe positive-ROI paths are HM_NONUNIFORM_TG (compute) and selective HM_APPLE3 + quad_* (keeping HM_XR10=0, HM_VTMTS=0, Safari HM_CA_B3A8=0).
Evidence: iOS 16.7 DSC Metal/QuartzCore/CoreImage/MPSCore/Espresso audit + phone/hmetal (tasks/GPU-08.md)

### L6 · 2026-12-05 00:18 · GPU-12/antigravity · rtel12d (8B44402C) · observed
Maps allocates a 44.3 MB 4x MSAA colour + 14.1 MB depth MTLStorageModeMemoryless pair every frame that is never bound in 2D panning. HM_MEMLESS_LAZY=1 (default) defers GPU BO creation until first bind (liveTex), cutting Maps kernel BO allocs 6.8x (1858->274), halving median GPU time (11.7->6.4 ms), and lifting Maps cold pacing to 68.0% on-time (gpu>vs 51.9%->31.1%).
Evidence: GPU-12 HM_MEMLESS_LOG + Maps pacing dumps + mosaic 16/16 on rtel12d

### L7 · 2026-12-05 00:18 · GPU-12/antigravity · rtel12d (8B44402C) · observed
kern.sweet_gpu_slumber=1 (full GX+CX rail collapse on screen-off) only executes inside the DCVS thread (dcvs_on & 1). Pairing kern.sweet_gpu_dcvs=1 with kern.sweet_gpu_dcvs_floor=625 and kern.sweet_gpu_slumber=1 keeps GPU locked at 625 MHz with 0 switches while awake (eliminating GPU-11's -4.6 pt CC ramp regression) while collapsing GX+CX (cx=0 gx=0) 1 s after sleep (14/14 cycles 0 errs, 295-298 ms wake). v4 bench pages hit 83.9% (stalls 134->11, lost/s 348->247), open2 55.4% (+8.3 pts).
Evidence: GPU-12 14-cycle slumber stress + 3x fpsbench gpu12-slumber vs gpu11-p54/gpu11-dcvs1-pr on rtel12d

### L8 · 2026-12-05 01:39 · GPU-08/antigravity · rtel12d (8B44402C) · observed
GPU-08 Phase 2: HM_NONUNIFORM_TG=1 (true non-uniform compute dispatchThreads:threadsPerThreadgroup: via lazy NIR variant using params[4..6] for exact threadsPerGrid + barrier-safe OOB guard + supportsNonUniformThreadgroupSize) works cleanly on Adreno 620. Opt-in HM_APPLE3=0, HM_QUAD_OPS=0, HM_GMEM_FBREAD=0 all A/B-rejected for default: HM_APPLE3+HM_QUAD_OPS regressed v4 open2 55.4->38.8% and pages stalls 11->21 with zero CoreImage/MPS speedup; HM_GMEM_FBREAD slowed CoreImage +15.8% (9.88->11.44 ms).
Evidence: tasks/GPU-08.md (host 408/408+216/216 A635/A620, mosaic 16/16, on-device gpu08bench NU 13x7 PASS 0/91 bad 0/165 OOB, 3x interleaved gpu08bench, pa benchsum gpu12-slumber gpu08-apple3-quad)

### L9 · 2026-12-05 01:39 · GPU-08/antigravity · rtel12d (8B44402C) · observed
Maps (VectorKit) binds a stencil-enabled MTLDepthStencilState even on passes with no stencil attachment, hitting HakiosMetal 'refused: ... a stencil test with no stencil attachment' (~7,145 refusals in 11s on both HM_APPLE3=0 and HM_APPLE3=1). Metal treats stencil test without a stencil attachment as a no-op; future GPU work can relax this refusal to a no-op instead of dropping Maps Glow/PolygonFill/DaVinci draws.
Evidence: klog.txt on rtel12d (8B44402C): Maps 4915 (HM_APPLE3=1) and Maps 5480 (HM_APPLE3=0, 7145 refusals in 11s)
- CONTRADICTED 2026-12-05 05:18 by GPU-13/owner on rtel12d (8B44402C): GPU-13 proved Maps stencil refusals (21,765/run) were caused by GPU-12 HM_MEMLESS_LAZY=1 bypassing Texture::plan (multisample && info->stencil) and HM_MSAA_FALLBACK on 4x MSAA Depth32Float_Stencil8; validating via Texture::plan + memoryless MSAA fallback reduced Maps stencil refusals to 0 while keeping the 44.3 MB MSAA colour target at 0 B.

### L10 · 2026-12-05 05:18 · GPU-13/owner · rtel12d (8B44402C) · observed
GPU-13: (1) hakios_metal_texture_new_memoryless must validate via Texture::plan + UBWC check and plugin.py must fall back to 1-sample memoryless under HM_MSAA_FALLBACK when 2DMultisample fails (e.g. Maps 4x Depth32Float_Stencil8), restoring 100% of Maps draws (21,765->0 stencil refusals) while keeping 44.3 MB MSAA colour at 0 B (15.8 MB pool). (2) Checking an immortal RAM mask cache + disk cache before CompileTurn/translate() in knownControlMask/knownReadMask eliminates 20-45 ms NIR uber-shader clones on HM_SPEC hits. (3) Implementing supportsSampleCount: (1/2/4) and maxThreadgroupMemoryLength (32 KiB) clears PhotosUICore/SceneKit refusals.
Evidence: tasks/GPU-13.md (host 410/410+16/16+216/216 A635/A620, mosaic 16/16, Maps 0 stencil refusals, Safari 95.8% on-time, pa benchsum gpu12-slumber gpu13: open 90.6%, open2 73.0%, close 96.9%, settings 98.9%, pages p95 33.3 ms)

### L11 · 2026-12-05 11:35 · GPU-14/owner · rtel12d (8B44402C) · observed
GPU-14: Integer air.render_target fb-fetch (Rive Metal PLS): Mesa nir_lower_fb_read hardcodes dest_type=nir_type_float32. Save per-target dest_type from nir_intrinsic_load_output before calling nir_lower_fb_read, restore it onto the lowered 2D txf, and store elementOf(dtype) into KernelTexture::element (zero cache-format or fixture churn).
Evidence: task/GPU-14 e8ad0d55c3 (merge 790d79af): 59/59 fixtures bit-identical, 412/412 A635/A620 tests pass, Spotify.log air.render_target uint refusals 128+ -> 0 (112 Rive PLS EC+HB pipelines ok)

### L12 · 2026-12-05 11:35 · GPU-14/owner · rtel12d (8B44402C) · observed
GPU-14: A620 W5/W8 colour-only slowdown root cause: hardware counters prove W5/W8/W9/W10/W12 all run THREAD128 and match Mesa 25.0.7 A620 regs bit-exact. W5 (2 instr) and W8 (5 instr) serialize to 1.04-1.57 concurrent waves (HLSQ_STALL_CYCLES_SP_FS_STAGE 75-82%, SP_STARVE_CYCLES_HLSQ 100%, SP_FS_STAGE_WAVE_CYCLES=0). Enabling blending on identical W8->W9 raises concurrency to 8.77 waves and speeds up 1.65x (15.10->9.13 ms); texturing (W10/W12) reaches 13.6 waves / 8 px/cycle peak (6.39 ms). Also wait for backboardd prewarm (~10 min) after an hmesa Mesa ID change before running fpsbench, and clear kern.sweet_gpuperf_sel after perfrun.sh.
Evidence: tools/agent/prof/perfrun.sh on A620 (HM_GMEM=0): W5 20.04 ms (1.04 waves), W8 15.10 ms (1.57 waves), W9 9.13 ms (8.77 waves), W10/W12 6.39-6.40 ms (13.2-13.6 waves); tasks/GPU-14.md

### L13 · 2026-12-05 16:17 · DSP-02/gemini · rdsp02d (218D689C) · observed
HM_GATE_FLAG_SURF (and HM_FLUSH_AFTER_SURF) in phone/hmetal/redfin/native_adreno_transport.cpp default to 1125x2436; under native 1080x2340 display, /var/local/hmetal/env MUST set HM_GATE_FLAG_SURF=1080x2340 or backboardd submits unflagged, leaving scangate_flag_pid==0 and causing sweet_app_gpu_gate to throttle backboardd itself.
Evidence: rdsp02c fpsbench2.tsv (dsp02-dma-gate2) + rdsp02d klog: flag display 200/98/144 unflagged 0; open2 on-time 35.3%->73.6%, GPU ms/fr 5.30->4.42 (-16.6%)
- CONTRADICTED 2026-12-05 22:38 by audit/gemini on rdsp06a1 (94802A4F): Superseded by DSP-05 (d285922f): HakiosMetal now queries canvas-width/height from IOMobileFramebuffer/disp0 automatically; HM_GATE_FLAG_SURF is override-only and dropped from /var/local/hmetal/env

### L14 · 2026-12-06 13:49 · GPU-17/antigravity · rtr-0005 (C1A0BF6E) · observed
GPU-17: On A620 (v->mergedregs=true), ir3.c:99-105 accounts IR3_REG_HALF into v->info.max_reg (max >> 3, two half regs per full reg), leaving v->info.max_half_reg=-1 (half_regs=0 in ir3sweep for all 8,566 compiled shaders). Direct AIR->NIR vs ir3 ISA audit confirms 3,268/3,268 (100%) live 16-bit shaders (55/55 QuartzCore) emit native hr* registers with zero unintended widening.
Evidence: GPU-17 Step 1 corpus audit (105 MTLB metallibs, 10,282 shaders, 8,566 ok, research/gpu17/step1_half.tsv)

### L15 · 2026-12-06 13:49 · GPU-17/antigravity · rtr-0005 (C1A0BF6E) · observed
GPU-17: On A620, forced GMEM (HM_GMEM=2,128) is 1.76-2.20x slower than sysmem on full-screen overlapping float framebuffer fetch (2.81 vs 1.59 ms/draw at 1080x2340; 310 vs 141 us/draw at 360x640) due to FLUSH_PER_OVERLAP per-tile serialization on a single CCU; HM_GMEM=auto correctly selects sysmem. Integer R32Uint fb-fetch passes (Rive Metal PLS) are unconditionally refused by gmemPlan (render.cpp:2888, f.element != kElemFloat) and run in sysmem at 3.39 ms/draw full-screen (2 attachments).
Evidence: GPU-17 Step 4 on-device gpu17_fbb A/B on rtr-0004 (tri_fb_fs + tri_fb_uint_fs, bit-exact ok=1 across HM_GMEM=0/auto/auto,128/2,128)

### L16 · 2026-12-06 13:49 · GPU-17/antigravity · rtr-0005 (C1A0BF6E) · observed
GPU-17: Across 16,719 iOS 16.7 metallib modules, 0 call air.simd_ballot/simd_all/simd_any and all 388 translate=ok non-helper SIMD callers are compute kernels (0 VS/FS, so A620 lacking a6xx_gen4 has_getfiberid in ir3_nir.c:844 affects 0 translated Apple graphics shaders). A small set of non-UI compute kernels hardcode Apple's 32-lane SIMD width (5-step simd_shuffle_xor 1..16 + simd_is_first, lane==31, or [32 x float] shared arrays indexed by thread_index_in_simdgroup), which drops/overreads lanes 32-63 on A620's 64-lane minimum wave size.
Evidence: GPU-17 Step 5 air2nir --report + --ll audit across 132 iOS 16.7 metallibs (16,719 modules)

### L17 · 2026-12-06 14:08 · GPU-18/antigravity · rtr-0007 (3B9F4BAA) · observed
Adreno A620 bindful ST6_UBO hardware descriptor table holds exactly 20 slots (0..19); ldc with UBO index >= 20 silently clamps to slot 19 on A620 (so sparse Metal [[buffer(25..30)]] or flattened argument-buffer UBO indices >= 20 read slot 19 unless compacted into 0..19 in NIR before ir3).
Evidence: GPU-18 live A620 ubo_probe compute test: slots 15..19 PASS exact canary, slots 20..34/47/63 all returned slot 19's buffer (0x20130000); Google Maps Filament shaders use argbuf members at UBO 26..34

### L18 · 2026-12-08 03:10 · GPU-19/antigravity · rmed04d3 (66D6A8E3) · observed
On live phone (HM_SCRATCH_FOLD=1 + hakios_metal_program_specialize KnownBuffer + compileStageFresh no-preamble retry), active fragment stages compile with pvtmem=0 (0 spilling variants across 13,931 cached .stage blobs / 499 stage names) despite unspecialized ir3sweep default-FC spills; the 25 cached vertex stages with pvtmem=512 all have max_freg<=32 vec4s (below A620's 48-vec4 budget) and emit stp/ldp strictly from dynamically-indexed AIR_OP_ALLOCA scratch structs.
Evidence: $P/research/gpu19/ + task/GPU-19 (a961389b): 1,551 shaders re-swept with 0 aborts; 424/424 A635+A620 host tests; mosaic 16/16

### L19 · 2026-12-08 04:06 · GPU-20/antigravity · rmed04d10 (3B75DBD1) · observed
A620 supports 4/8-byte kElemUint and kElemInt render targets in GMEM when rbBlitInfo passes sample0 (non-float) and clearWords uses R2D_INT32/INT16/INT8; sparse integer fb-fetch passes (<=8 tiles or with linear color0 + memoryless attachments) fit 7 binned GMEM tiles with DontCare memoryless stores eliminating DRAM loads/stores on scratch targets (Spotify Rive 420x420 45.99->15.63 ms 2.94x, steady 28.5->61.9 fps).
Evidence: task/GPU-20 (0dff22cd), 3x interleaved Spotify A/B in $P/research/gpu20_ab/, gpu20_fbb ok=1, mosaic 16/16, host 425/425 A635+A620

### L20 · 2026-12-09 16:05 · GPU-21/mcp · rsys10b-cold (4CDD48C0) · observed
SPIRV-Cross / Filament shaders (e.g. Google Maps main0+main0) assign explicit [[user(locnN)]] attribute IDs and omit unused VS outputs from the FS signature; positional VAR0+ordinal linkage shifts FS bary.f inputs (including flat int instance_index) onto the wrong VS registers. Matching air.vertex_output and air.fragment_input operand key+1 strings in linkProgram fixes the linkage while keeping Stage binary-compatible.
Evidence: task/GPU-21 7b7804b2: 24 pulled Maps format-5 stages (VS 2dfe86a3 8 vo locn0,4..10 -> FS d3cb2365 7 fi locn4..10; FS 6b23cbe0 locn5,9), 444/444 CA pipelinelib pairs 0 mismatches, host 430+17+220 A620/A635 PASS, mosaic 16/16 PASS

### L21 · 2026-12-09 17:23 · GPU-21/mcp · rsys10b-cold (4CDD48C0) · observed
SPIRV-Cross / Filament AIR v2.4 shaders emit pointer bitcasts on runtime pointer selects (AIR_VAL_PTR_SELECT) and Apple Metal emits value-struct phis ({ <4 x half>, i8 }) across conditional texture sample branches; air_to_nir must recurse bitcast_ptr over AIR_VAL_PTR_SELECT and decompose value-only aggregate AIR_OP_PHI to per-leaf NIR registers.
Evidence: GPU-21 2026-12-09: sweeping all 1,017 Google Maps MTLBs (1,066 functions) found 8 Filament main0 VS refusals (mtlb_0760..0772, SIGABRT in maps[4313]) and 1 GMSShaders breadcrumbFragmentShader FS refusal; task/GPU-21 5f6d6784 brought corpus to 1,066/1,066 ok and 0 runtime refusals.

### L22 · 2026-12-10 05:18 · GPU-24/pi · rtr-0036 (680276C4) · observed
air_to_nir.c resolve_pointer_phi skipped unvisited RPO loop back-edges (!live[pred]), freezing every loop-carried pointer phi (e.g. MPS cnnConvArray 3x3 weight row advance) at its entry offset and reading row 0 three times -> exponential activation blowup/NaN in all CoreML/Vision networks; fixed by checking rpo_pos[pred] >= rpo_pos[my_block]
Evidence: GPU-24 2026-12-10: MPSCNNConvolution 3x3 all 9 positions 0/9->9/9 PASS; VNClassifyImageRequest & VNDetectFaceRectanglesRequest now match CPU reference to 3 decimals

### L23 · 2026-12-10 05:18 · GPU-24/pi · rtr-0036 (680276C4) · observed
Espresso/CoreML wraps writable CPU input/output tensors with newBufferWithBytesNoCopy (often deallocator:nil) and reads GPU results from its original CPU pointer; without CPU<->GPU sync on writable caller pages (probed once via vm_region_64 VM_PROT_WRITE to skip read-only weights), Vision networks read all zeros
Evidence: GPU-24 2026-12-10: VNClassifyImageRequest 1303 classes went from all 0.0000 to real GPU probabilities matching CPU (adult 0.996, people 0.996, 20.4x less CPU)

### L24 · 2026-12-10 09:39 · SYS-13/pi · rtr-0046 (32F582F7) · observed
Do NOT shrink redfin's 920 MB static GPU pool (sweet_gpu.c gpool_ranges): under realistic stacked multitasking (Photos + Settings + Safari + Camera + Vision), gpool_peak reached 773 MB out of 920 MB (84% utilization, only 147 MB headroom, 0 refusals) even without a 3D game.
Evidence: SYS-13 2026-12-10 rtr-0045 kern.sweet_gpu_pool_info: baseline used=234 MB peak=558 MB; stacked Photos+Settings+Safari+Camera+Vision used=698 MB peak=773 MB free=404 MB largest=308 MB refused=0.

### L25 · 2026-12-10 12:43 · GPU-27/pi · rtr-0051 (4497E61E) · observed
Narrow single-level non-RT 2DArray/3D textures (e.g. MPS/Espresso 1x14 RGBA32Float x 132) can use 64-byte linear pitch (PITCHALIGN=0) on A620 TP+IBO per fd6_layout.c:180-182; combined with A620's fixed 4 KB ARRAY_PITCH granularity, avoiding 64*cpp (512/1024 B) row padding cuts mediaanalysisd-service slice allocations 2x-5x without raising kern.sweet_gpu_cap_mb
Evidence: task/GPU-27 c71302ae68: 1x14x132 RGBA32F 2,162,688->540,672 B, 12x12x360 RGBA16F 2,949,120->1,474,560 B; probe tex_fill_arr/3d 0 faults; Vision GPU PASS

### L26 · 2026-12-10 14:43 · GPU-26/pi · rtr-0057 (C0D7BE00) · observed
CoreAnimation HDRProcessing hdr10_packed420_cif10 writes linear half4 into w30r (BGR10_XR_sRGB) via a compute kernel; without CommandBuffer::xrRedirectCompute() redirecting compute image writes through the RGBA16Float XrTarget companion + xrEncodeAppend(), raw UNORM10 values (<384) land directly in w30r and decode as negative/crushed-black linear light.
Evidence: GPU-26 task/GPU-26@a2829bea live rtr-0057 capture logs/gpu26/w30r-p1.bin: dmcurve.py mean out(lin) jumped from -0.50/-0.11/-0.02 to +0.037/+0.245/+0.244 at 1.6/53.5/115.8 nits with 0.0% negative pixels and R/G=1.096 B/G=0.809

### L27 · 2026-12-11 19:31 · GPU-28/claude · rtr-0060 (A58D607E) · observed
UI micro-stutter on rtr-0060 is mostly backboardd composition cost, not app CPU: of 1845 slipped frames (>=2 vsyncs at 90 Hz) during gestures in a 180 s owner session, 38% had backboardd frame GPU > 1 vsync and 29% backboardd CPU+GPU together > 1 vsync; only 11% were the app not committing. GPU at max DCVS 625 MHz throughout. 98% of render passes run sysmem (bypass); over-budget CBs carry 5.6 full-screen 1125x2436 load/store passes (9.2 ms) vs 2.6 (4.2 ms) in on-time CBs: ~1.6 ms per full-screen pass, so cost scales with the number of full-screen passes CA splits a frame into.
Evidence: GPU-28 logs/sessions/gpu28-manual-1211-191732 (HM_PERF=0xf: per-encoder WFI inflates GPU times slightly): session-analyse report.txt, gpu/c0*.txt (hm-passes), gpu/frame_causes.json; klog SWEET GPU DCVS 625:~4950 ms per 5 s

### L28 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
backboardd UBWC offscreen render targets (HM_UBWC_RT=1): large CA blur targets win big, small multi-tap downsamples lose when they sample UBWC (wide-stride taps cross 16x4 blocks: TP L1 miss ~92 -> 100 %). So the floor is HM_UBWC_MIN=500x500 (catches 509x1099); 128x128 regresses the small passes. Shipped in GPU-30 with HM_UBWC_ZERO=12288 and *:HM_UBWC_RT=0 for every other process.
Evidence: GPU-30 HM_PERF=0xf CC traces (logs/traces/gpu30-{base,ubwc500,ubwc128}-cc): 568x1224 clear/store 1.73 -> 0.60 ms, 1127x2438 5.32 -> 2.91 ms; 144x308 2.03 -> 2.95 ms, 287x615 p90 2.13 -> 3.01 ms; fpsbench gpu30_base -> gpu30_u500 cc on-time 77.6 -> 83.3 %, GPU p95 18.1 -> 16.2 ms (single runs)

### L29 · 2026-12-12 02:22 · GPU-31/claude · rtr-0062 (FEDA2604) · observed
backboardd frame latency has a CPU stage between CA commit and the GPU: with HM_DEFER=1 the hakios.metal.defer thread records PM4 for ~2x the CA thread time (dq p50 5.0 ms CC / 2.2 ms home pages per frame CB vs enc 2.8 / 0.85 ms), so the kernel submit lands 2.4 / 1.3 ms (p90 4.7 / 2.6) after -commit. The scanout gate is not the serial cause (GPU_GATE in 8.5% of CPU+GPU-serial slipped frames vs 3.6% on-time). kern.sweet_edge_pref=2 does not change dq/ks.
Evidence: GPU-31 2026-12-12: HM_TRACE=1 C records (logs/analyses/gpu31/t1-*.hmt, e1/e2-*.hmt); gate-vs-frames.txt over gpu28-manual frame-causes.json

### L30 · 2026-12-12 20:07 · GPU-33/gemini · rtr-0062 (FEDA2604) · observed
CA HM_ENC FNV-1a labels are #c3bbaf24=com.apple.coreanimation.assembly-encoder and #5624f77f=com.apple.coreanimation.offscreen-encoder. In CC (gpu31-blur, 605 CBs), 71.9% (856/1190) of 1125x2436 splits are independent #c3bbaf24 clear/store 207x459 slider assemblies with 0 framebuffer reads (hoistable); 0/1193 1125x2436 passes write color1 without fbRead, while unscissored 0,0,1125,2436 color1 attachment_clear_frag_lph costs 430.8 us/frame vs 1.7-2.5 us scissored.
Evidence: apple-ref/16.7 QuartzCore strings FNV-1a; logs/traces/gpu31-blur/trace.swtr; logs/analyses/gpu31/w64-a.hmt; logs/hmt/gpu05-memless1-prof-1202-0019/backboardd-10315-7.hmt; logs/gpu04/prefix-{all,open}.log

### L31 · 2026-12-13 01:12 · GPU-33/antigravity · rtr-0062 (FEDA2604) · observed
GPU-33: HM_CLEAR_DCE=1 (default ON since cd788eb0) shrinks memoryless color1..N clears to live-rect union (or CP_NOPs dead clears), winning 3x interleaved fpsbench open +3.2 pts (74.9->78.1%), settings +1.0 pt with hitches halved (24->12), close2 +0.4 pt, mosaic 16/16. HM_PASS_HOIST=1 stays opt-in (0): CoreAnimation's 207x459/207x460 CC brightness/volume slider passes look independent on draw 1 (attachment_clear) but sample the 1125x2436 backdrop on a later fixed_vert_lph_spc+fixed_frag_lph_cph draw (true late RAW hazard -> hoist-abort-late), and 269x107/101x67/256x64 trip immediate RAW; sub-rect backdrop hoisting in sysmem has no GMEM load/store savings to justify per-draw UV extraction cost.
Evidence: GPU-33 3x fpsbench A/B + HM_DD=1 + HM_PERF=0xf CC traces + mosaic 16/16 (cd788eb04c)

### L32 · 2026-12-13 02:53 · GPU-31/antigravity · rtr-0062 (FEDA2604) · observed
GPU-31 Part 3 (hmetal CPU hotspots): (1) Gpu::submit had an O(N*M) nested linear scan without break over cmd.keep (~200-300 BOs/frame); replacing with a 512-slot open-addressed handle table + 256-slot dedup in CommandBuffer::use() + O(1) pm4::ibRuns fast path cut submit 532->321us (-40%). (2) render.cpp zeroed/copied ~13.5KB/draw (~3.5MB/frame on CC) via StageTextures/GfxIbos/DrawCache/GroupKeys/df plus ~768 dead heap allocs/frame; updating open_->cache/groups in place on joins and skipping dead vector/memset traffic cut CC dq p50 5636->4981us (-11.6%) and ks p50 2653->2015us (-24.0%). (3) HM_PROF=1 now logs row-by-row via render::setNotice to bbd-hm.log (backboardd stderr goes to /dev/null and hm_print truncates >1 KiB). (4) Pre-existing hmbench.m:742 debug pixel sample pts[k] reads up to y=2300, causing intermittent ASLR SIGSEGV at --size 360x640; pass MOSAIC_SIZE=1080x2340 when needed.
Evidence: builds/hmetal-mesa/task_GPU-31-2fbf04c09f; logs/analyses/gpu31/p3-{opt0,opt1,pass3}-{cc,pages}.hmt; pa benchsum gpu31-p3-base gpu31-p3-opt

### L33 · 2026-12-13 13:19 · GPU-34/antigravity · rtr-0062 (FEDA2604) · observed
GPU-34 Part A/B: (1) Caching Texture::sampledDescriptor(), lock-free ProgramMemo dropMask/noticeOnce, inline PushedRange, O(1) vertexFormatInfo LUT, live DirectDedup cull offsets (skipping cullFindDraws PM4 decode), and caGeometry cleanup cut CC ks p50 2015->1908 us (-5.3%) and Pages dq mean 3005->2810 us (-6.5%) / ks 1963->1719 us (-12.4%); finishRecycle is only 67 us/buf vs finishHandlers 607 us/buf (ObjC/CA completion). (2) Settings open2 (80.9% gpu>vs, 12.9 ms p50) is A620 fill/ALU bound across 3 sequential 1125x2436 sysmem passes = 10.12/12.21 ms at 192-196% SP busy (0.005 ms inter-encoder gaps).
Evidence: GPU-34 961db68f0d: 444/444+18/18+226/226 a620 tests, mosaic 16/16 (360x640), logs/analyses/gpu34/{parta-cc,parta-pages}.hmt, open2.swtr hm-passes, 2x ABBA pa benchsum gpu34-base gpu34-opt (cc 83.9->84.9% stalls 35->29 lost/s 240->223, pages 84.8->85.4%, close2 93.5->97.1%)

### L34 · 2026-12-13 22:35 · GPU-36/rorya · rtr-0065 (A42A18BD) · observed
Never call ml_io_map_wcomb for large GPU buffers (e.g. A6_POOL_SIZE 16MB + PT_EXTRA 8MB): it allocates KMA_NOFAIL in the 32MB io_submap and panics at early boot; also WC over kmem_alloc_contig managed RAM aliases the cacheable physmap. Allocate from unmanaged HLOS gpool (sweet_gpu_pool_alloc_owned_quiet) and map via ml_io_map_unmappable(..., VM_WIMG_WCOMB) into kernel_map.
Evidence: GPU-36 rtr-0063/0064 early panic vs rtr-0065 pool wc=1 verified

### L35 · 2026-12-13 22:35 · GPU-36/rorya · rtr-0065 (A42A18BD) · observed
kern.sweet_defer_pbind=1 (thread_bind_cluster_type(th, 'P', false) in sweet_ui_thread_named) pins hakios.metal.defer strictly to P-cluster (CPU6/7), cutting A55 E-core spill from 16.2% to 0.0% (1561.9ms/1561.9ms on CPU6/7 in 8s CC trace).
Evidence: GPU-36 rtr-0065 trace logs/traces/gpu36-pbind-1213-222008

### L36 · 2026-12-13 23:37 · GPU-37/rorya · rtr-0065 (A42A18BD) · observed
HM_FS_MIN_REGS=downsample_8:24,downsample_4:24 raises SP_FS_CTRL_REG0.FULLREGFOOTPRINT to 24 on Adreno 620 TP-L1-thrashing blur downsamples (bit-exact, zero shader change), hitting a U-curve optimum at 24 regs (CC 6s trace GPU mean 5.07->4.86ms, perf 5.26->4.89ms; 32/40 regress).
Evidence: GPU-37 6-point sweep + HM_PERF paired trace + 16/16+8/8 mosaic

### L37 · 2026-12-14 00:21 · GPU-39/rorya · rtr-0067 (DEB53EE5) · observed
GPU-39 Part 1: kern.sweet_ui_pbind=15 (soft-binding display + render-server + SpringBoard/appmain to P-cluster via TH_SFLAG_BOUND_SOFT) cuts UI critical-path CPU time -13.7% (2621->2261 ms, 0.0% A55 E-core spill across all 4 UI threads); partial binding pushes the unbound UI thread MORE onto A55 (19.4->33% or 40.9->52.2%). ABBA fpsbench confirms pages 82.1->83.3% (hitches 14.2->12.6/100), open 86.4->89.5%, settings hitches 6->2 (0 stalls, fps 34.2->36.8), cc stalls 33->26.
Evidence: rtr-0066 pa trace sweep (pbind=0,1,5,9,13,15) + ABBA fpsbench gpu39p1-base vs gpu39p1-pb15; verified boot rtr-0067 (2d485779)

### L38 · 2026-12-14 01:59 · GPU-39/rorya · rtr-0069 (7C0977B9) · observed
GPU-39 Part 2: Adreno 620 hardware clock gating (a620_hwcg: 49 RBBM_CLOCK_* regs + GMU AO CGC 0x23b09..0x23b0b + GMU_GX_SPTPRAC_CLK_CTL 0x1a880 wrap + RBBM_CLOCK_CNTL=0x8aa8aa82) and CP_PROTECT (a650_protect: 39 ranges across 48 slots, CP_PROTECT_CNTL=0xb where bit 3 is LAST_SPAN_INF_RANGE) run cleanly by default on rtr-0069 (0 GPU/CP_PROTECT faults, live RW sysctls kern.sweet_gpu_hwcg & kern.sweet_gpu_protect). Upstream GMU IFPC was intentionally deferred because XNU holds OOB GPU_SET while awake; enabling IFPC requires releasing OOB GPU_SET between frames and bracketing every GX MMIO read/write (CP_RB_WPTR/RPTR, RBBM_STATUS, RBBM_INT_*, perfctrs) with OOB GPU_SET/CLEAR to avoid SError bus faults on GX collapse. kern.sweet_rpmh_sw=2 (screen-off MC0/SH0 drop) passed an 8s sleep/wake cycle cleanly on rtr-0069 (errs=0, frames moving on wake).
Evidence: rtr-0069 verified 16+ min smoke, 0 faults, warm fpsbench + 8s sleep/wake test

### L39 · 2026-12-14 13:07 · local · rtr-0071 (F5BFA842) · observed
PencilKit CAMetalLayer XR10 (550/551) + GPU pool background trim: m2shim sets HM_XR10=0 in every process to keep CA compositor layers BGRA8, so HMPluginSpec's hm_xr10_allow_cametallayer() uses HM_XR10_LAYER=0 (not HM_XR10=0) as opt-out and only returns YES for non-backboardd -[CAMetalLayer setPixelFormat:] callers; Texture::make supports own-memory two-plane 550/551 with 4-row TP padding. For GPU pool pressure, hakios_metal_device_trim() now calls trimQueuesForGpu(gpu, true) and CommandQueue::trim(true) drops ALL idle command streams (keepStreams=0); UIApplicationDidEnterBackgroundNotification always purges+trims before suspension.
Evidence: GPU-41 (1eeb842171): Notes drawing visually verified 0 crashes/0 refusals; Apple Maps background trim rose 13.47 -> 51.79 MiB
