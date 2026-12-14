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

### L5 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
HM_UBWC_ZERO matters: render-target buffers come back recycled and unzeroed, and a UBWC target above HM_UBWC_ZERO KiB (default 2048) only gets its flag table zeroed. CA does first-use such targets with a scissored dontcare pass, so pixels outside the scissor are the previous owner's bytes. HM_UBWC_ZERO=12288 covers every CA blur target up to 1127x2438 (~11.1 MB). Separately: the UbwcRules default is 512x512 (texture.hpp:57, since 58c1ecfb); plugin.py:579 prints 'unset(16x16)', which is a stale label (fix queued in GPU-32), not the default.
Evidence: GPU-30 HM_UBWC_LOG=1 klog 2026-12-11 23:15:26: 'made 513x1103 ... 2564096 bytes ... flags zeroed' then 'first use of UBWC 513x1103 ... by a dontcare pass' with 'scissor 0,0 147x295'; git log -S'minWidth = 512' texture.hpp

### L6 · 2026-12-13 01:30 · GPU-32/antigravity · rtr-0062 (FEDA2604) · observed
GPU-32 fixed HM_SPEC_ASYNC=1 (b2a3e72a): besides adding && !start to the 5s wait loop, HM_SPEC_STEAL (default ON, hm-int5) also aborted HM_SPEC_ASYNC worker blocks because wait==1 stored NSNull instead of hm_spec_queued(); guarding HM_SPEC_STEAL with !wait fixes both. Cold-cache A/B: 32/32 async compiles completed, 0 >50ms encode hitches (max 47.9ms) vs 6 >100ms encode freezes (max 331.3ms) sync, 0 visible missing layers on CC/long-press/Spotlight, mosaic 16/16. Left opt-in (0) because warm-cache disk hits cost only 1-2ms sync whereas async drops frame-1 draws before checking disk cache.
Evidence: GPU-32 cold-cache A/B PID 4184 vs 4673 + gpu32-a1/a0 shots + mosaic 16/16 (b2a3e72a77)

### L7 · 2026-12-13 13:19 · GPU-34/antigravity · rtr-0062 (FEDA2604) · observed
GPU-34 Part C promoted backboardd:HM_SPEC_ASYNC=1: hakios_metal_program_specialize_cached probes memo/disk/seed stage caches synchronously (using knownControlMaskCached so AIR is never translated on a miss) before falling back to dispatch_async. Warm shaders hit synchronously in 0.88-1.22 ms (25/25 hits, 0 dropped draws, clean Home/CC visual shots under HM_UBWC_DISPLAY=0) while cold misses compile asynchronously with 0 >100 ms freezes. Also confirmed HM_PROF=2+HM_DEFER=1 UAF (L3) was already fixed in DSP-15 via hakios_metal_cb_defer_thread.
Evidence: GPU-34 2e0642005a cold->warm isolated cache test (cold: 0 cached / 25 async; warm: 25 cached / 0 async / 0 left_out), logs/shots/gpu34-partc-{home,cc}-*.png, 2x ABBA fpsbench gpu34-opt

### L8 · 2026-12-13 17:09 · GPU-35/antigravity · rtr-0062 (FEDA2604) · observed
HM_FS_WAVE64_NOTEX=1 (enabled *:HM_FS_WAVE64_NOTEX=1 on A620) runs short non-textured colour-only fragment stages (<=64w, 0 tex/IBOs, !fbRead) in THREAD64, curing the A620 W5/W8 HLSQ->SP_FS wave-retirement bubble (2.15->0.80ms, open2 gpu>vs 84->0%, settings gpu p50 4.5->1.9ms). Textured fixed_frag_lph_cph regresses +6%..+27% in THREAD64 and blur shaders are flat; scope strictly to non-textured short stages.
Evidence: GPU-35 ee951d9b5a, 3x base vs 2x fastl3 fpsbench

### L9 · 2026-12-13 17:09 · GPU-35/antigravity · rtr-0062 (FEDA2604) · observed
HM_FETCH_ORDER=3 must guard geometry extraction with needFetchRect = trackFetchDirty && (program.fs.fbRead != 0 || (joins && !open_->fetchDirtyFull)); eagerly running caGeometry on non-fbRead passes adds ~+0.85% bbd CPU and -2..3% cc/pages on-time, while the lazy guard eliminates CPU overhead on ~95% of draws and keeps the -1.1ms CC gpu p95 saving.
Evidence: GPU-35 gpu35-opt vs gpu35-opt-nol3 vs gpu35-fastl3 fpsbench

### L10 · 2026-12-13 22:35 · GPU-36/rorya · rtr-0065 (A42A18BD) · observed
writeFileAtomically() in compiler.cpp must call fchmod(fileno(f), 0644) because systemd-run --user runs with umask 0002 (creating 0664 files rejected by stageCacheLoad's S_IWGRP check); fixes pre-existing a_cached_stage_that_does_not_hold_together host test failure.
Evidence: GPU-36 Part A 447/447 Mesa a620 host tests passing

### L11 · 2026-12-13 23:37 · GPU-37/rorya · rtr-0065 (A42A18BD) · observed
parseDrawSkip() previously returned kSkipAll before checking HM_SKIP_PROG when HM_DRAW_SKIP=all/unset; fixed and defaulted to noinv (kSkipProgImm|kSkipProgInv) on __APPLE__, skipping per-draw 5-stage HLSQ_INVALIDATE_CMD, shader-config regs, and compile-time immediate reloads on consecutive same-program draws (16/16+8/8 mosaic exact, SpringBoard dock clean).
Evidence: GPU-37 0ddcb22b4b mosaic + Home/CC visual checks

### L12 · 2026-12-13 23:37 · GPU-37/rorya · rtr-0065 (A42A18BD) · observed
HM_UBWC_FASTZERO=1 avoids 10.9-14.2ms cold UBWC RT CPU memset stalls by zeroing only the ~16-32KB UBWC flag buffer on CPU and deferring pixel zeroing to GPU CP_BLIT solid-zero on non-Clear first use (skipped on full sysmem LoadAction::kClear).
Evidence: GPU-37 0ddcb22b4b mosaic 8/8 UBWC exact, fpsbench open gpu p50 8.8->5.4ms

### L13 · 2026-12-14 01:22 · GPU-38/rorya · rtr-0068 (D6BCD92C) · observed
GPU-38 factorisation: HakiosMetalCA.orig.m is now committed verbatim and plugin.py is replaced by 6 warning-clean (-Wall -Werror) ObjC modules under phone/hmetal/bench/plugin/. When splitting C++ sources under phone/hmetal/upstream/src/, keep all 3 build manifests in sync (upstream/Makefile, redfin/tests/Makefile with src/ prefix, and phone/hmetal/build.sh including the CB hash). In XNU, sweetmtl=1 (v1 SweetMetal) and Pixel 4/4a A6_GPU_ID branches are retired while sweetmtl=2 (SweetMetal2/Turnip fallback) and sweetmtl=3 (HakiosMetal) remain intact; sweet_gpu.c is split with sweet_gpu_perf.c and sweet_fb_sysctl.c registered in xnu/src/bsd/conf/files.
Evidence: GPU-38 verified: hmetal-mesa 44fe8e60cd (442+18+228 tests), rtr-0068 verified 11+ min smoke, mosaic 16/16 + 8/8 UBWC exact, HM_UBWC_DISPLAY=0 shots clean, fpsbench parity (pages 84.4%, settings 98.5%, cc 84.8%)

### L14 · 2026-12-14 01:59 · GPU-39/rorya · rtr-0069 (7C0977B9) · observed
GPU-39 Part 2: (1) air_to_nir.c previously ran nir_lower_vars_to_ssa only when helper functions existed; running it unconditionally gives every single-function Metal shader SSA promotion. (2) compileVariant() now retries preamble spills directly on the unmutated shader->nir (ir3_context_init clones it) using a stack-local ir3_compiler copy with has_preamble=false, avoiding double translation and thread-unsafe global mutation, and covering compute too. (3) Adreno 620 (a6xx_gen1) has no LRZ feedback/dir-tracking/fast-clear; HM_LRZ=1 applies to GMEM 1x depth+clear passes using 2D CP_BLIT clear (FMT6_16_UNORM + R2D_FLOAT32) and tu_lrz state machine. (4) CP_SET_DRAW_STATE pre-baked GPU blocks (HM_DRAW_STATE=1 on __APPLE__: Group 0 VPC BINNING|GMEM|SYSMEM, Group 1 FS_IN_OUT GMEM|SYSMEM) let A620 CP skip FS_IN_OUT during RM6_BIN_VISIBILITY; rebuilding hmesa changes HAKIOS_METAL_MESA_ID and invalidates the on-device shader cache, causing transient high backboardd CPU (~95%) on the first post-install run until warm (~29.5%).
Evidence: hmesa af04011597 (59/59 gen-fixtures) + hmetal-mesa bca78413aa (443+18+222 tests, mosaic 16/16+16/16 GMEM+8/8 UBWC exact, warm fpsbench bbd 29.5% settings gpu p95 1.9ms)

### L15 · 2026-12-14 02:23 · GPU-40/rorya · rtr-0069 (7C0977B9) · observed
GPU-40: Never drop a std::shared_ptr<Texture> obtained from gTextures.lock() while holding gIdLock (non-recursive std::mutex): if another thread concurrently releases the last strong ref, Texture::adopt()'s custom deleter runs on the same thread and re-locks gIdLock, permanently deadlocking backboardd (pre-existing GPU-16 bug in Texture::purgeDecodedCopies, texture_codecs.cpp:911-919). Always move non-matching/stale shared_ptrs into a local vector declared before the lock_guard (matching command.cpp:604 for gSurfaceLock) so destructors run strictly after unlock.
Evidence: rtr-0069 SMP backboardd[689] dump t=1453.9s (t10+t5 at 0x14dbd8) + 444/444 host tests incl. concurrent purge_decoded_copies stress test
