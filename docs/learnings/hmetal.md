# Learnings: hmetal

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn hmetal --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-07 19:46 · DSP-14/owner · rdsp13a (1BD0A572) · observed
On Apple AGX, MTLTextureDescriptor.rotation (1..3) rotates render-target rasterization only while shader sampling (setFragmentTexture:) reads the unrotated IOSurface in unrotated IOSurface UVs; turned HakiosMetalTextures must flush pending turned draws into _turnedSurface and bind _turnedSurface when sampled
Evidence: backboardd-2422.hmt C 1406 P 8/9 Brightness Slider UVs (206..918/1125, 1245..1452/2436) & frame 1648 CC close; fixed in f2b5e542

### L2 · 2026-12-07 19:46 · DSP-14/owner · rdsp13a (1BD0A572) · observed
CoreAnimation GammaLUTs ([[buffer(7)]], 131072 B = 2x[32768xhalf]) executes 6 divergent 16-bit SSBO loads/px (~24.45 ms/draw on A620 UCHE ldib in edr_scale_lph); lowering before ir3_finalize_nir (prior to ir3-ssbo-subdword widening) to a 256x256 FMT6_16_UINT TP txf/isam texture fetch eliminates all SSBO descriptors and caches LUT reads in TP L1 bit-identically
Evidence: bbd-hm.log HM_PROF=2 edr_scale_lph 24.45ms + compiler_test/render_test dsp14_gamma_lut_* 420/420 A635+A620; f2b5e542

### L3 · 2026-12-07 21:57 · DSP-14/claude · rdsp14b (F2D7B5C1) · observed
HM_PROF>=2 with HM_DEFER=1 can abort backboardd: hm_pf_done (plugin, hm-int8 pace line) keeps a raw hakios_metal_queue pointer (dqueue) and calls hakios_metal_queue_defer_thread on it every pace window; once CoreAnimation releases that queue the Deferrer is gone and std::mutex::lock throws system_error on the hakios.metal.waiter thread -> SIGABRT. Profile only briefly, or fix by caching the description / holding the queue.
Evidence: rdsp14b + 8b196ffc, HM_PROF=2: backboardd[1271] SIGABRT 21:54:53, CrashReporter backboardd-2026-12-07-215453.ips: CommandQueue::waiter -> CommandBuffer::finish -> hm_completed -> hm_pf_done -> hakios_metal_queue_defer_thread -> Deferrer::describe (c_api.cpp:146) -> std::mutex::lock -> __throw_system_error

### L4 · 2026-12-12 00:25 · GPU-30/claude · rgpu30a (FEDA2604) · observed
HM_SPEC_ASYNC=1 never compiles: in hakiosProgramFor: the async branch (mine->start) falls into the old 5 s wait-for-queue loop, which returns before the if(start) dispatch_async. Denied/blamed uber programs (HM_DENY) then block the render thread 5 s per new configuration and the draw stays left out. Fix: add && !start to the old wait block.
Evidence: rgpu28c klog 2026-12-11 23:33:55-23:34:36: being compiled / failed or not done in 5 s pairs every 5.8 s, backboardd 1-2 submits per 5 s; plugin.py HM_SPEC_ASYNC edit near line 2332
