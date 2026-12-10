# GPU-27: Shader translator and draw coverage: Maps stencil refusals, feedback loops, depth/stencil reads, indirect draws, GPU-24 leftovers

| | |
|---|---|
| State | done |
| Owner | GPU-27/pi |
| Branch | `task/GPU-27` (worktree `~/wt/GPU-27`) |
| Priority | tier 2 of 4 |
| Value / complexity | 3/5 (Maps draws that are dropped today; whatever else live apps are refused; Photos analysis memory errors) / 3/5 (part 1 small; part 2 sized by its triage) |
| Phone use | medium (Maps and app runs with hm logs, then A/B checks; mostly host-testable) |
| Owner needed | no (optional glance at Maps after part 1) |
| Depends on | nothing |
| Related | GPU-08, GPU-13, GPU-17, GPU-19, GPU-21, GPU-24, GPU-25, GPU-26 (also edits HakiosMetal's compiler: coordinate), SYS-13 (GPU pool sizing), `docs/learnings/gpu.md` |
| Kernel changes | none expected; commits on `task/GPU-27` in `phone/hmetal/` |

## Problem

What is left of "sprint 3" (shader translator coverage) after GPU-24 and GPU-25, plus two open points GPU-24 found and
did not track.

1. **Maps loses draws to a stencil refusal.** VectorKit binds a stencil-enabled `MTLDepthStencilState` on passes with
   no stencil attachment. `render.cpp:1850-1852` refuses the draw ("a stencil test with no stencil attachment"):
   ~7,145 refusals in 11 s, dropping Glow / PolygonFill / DaVinci draws (`docs/learnings/gpu.md`, GPU-08 side
   finding). In Metal a stencil test with no stencil attachment has no effect; the draw should run as if the test were
   off. The depth check right after it (`depthTest && pass.depth == nullptr`) should be read the same way.
2. **Translator gaps from the GPU-17 sweep that nobody matched against live use** (counts from GPU-19; the sweep
   compiled without function constants, so they overstate):
   - sampling and storing the same texture in one shader, and in-pass feedback loops / texture barriers: 87;
   - reading only the depth or only the stencil part of a depth-stencil texture: 205;
   - argument-buffer pointer patterns: ~400, mostly MPS / Metal.framework. GPU-24 found 0 of them in the CoreML
     features it measured; GPU-19 found one camera compute shader.
3. **Indirect draws and dispatches** (`drawPrimitives:indirectBuffer:`, `drawIndexedPrimitives:...indirectBuffer:`,
   `dispatchThreadgroupsWithIndirectBuffer:`, indirect command buffers / `executeCommandsInBuffer:`) appear only in the
   plug-in's trace table (`bench/plugin.py:4599-4613`) and look unimplemented. Unknown whether anything calls them.
   The A620 has `CP_DRAW_INDIRECT` / `CP_EXEC_CS_INDIRECT`.
4. **GPU-24 leftovers:**
   - `mediaanalysisd-service` logged ~49k ENOMEM failures against the 4 KB-per-slice limit on 2D array textures.
   - Live Text "Accurate" (`VNRecognizeTextRequest` accurate): stage 1 (the detector) runs on the GPU with no
     refusals, but stage 2 (an XPC language-model daemon) hangs on both CPU and GPU. Possibly not a GPU problem at all.
5. **Only if the triage shows a caller:** tessellation (`[[patch(...)]]`, 419 sweep failures, mostly AvatarKit; needs
   an Apple3 answer to AvatarKit too) and 1D / multisample-array texture views (`texture.hpp:208`: only 2D served).

## Goal

- Maps draws everything it asks for, with no stencil refusals.
- A short list of which translator and draw gaps live apps actually reach, each fixed or refused on purpose with a
  reason.
- The two GPU-24 leftovers diagnosed, and fixed here if they are HakiosMetal's.

## Steps

### Part 1: Maps stencil (small, do first)

1. In `render.cpp`, when `st.enabled` and the pass has no stencil attachment, run the draw with the stencil test off
   (and log it once per pipeline) instead of refusing. Do the same for a depth test with no depth attachment, if
   Metal's rule is the same there (check the Metal docs and the validation layer's behaviour).
2. Host test: a draw with stencil enabled and no stencil attachment renders the same as one with stencil disabled.
3. Phone: Maps for a few minutes (standard and satellite, zoom and pan). The refusal count goes to 0, and glows, polygon
   fills and 3D ground draw. Before/after screenshots. Mosaic gate.

### Part 2: triage against live use

4. Collect the refusals live apps produce now: run Maps, Photos (browse, edit, Memories), Safari, Camera, Weather,
   Notes/PencilKit, App Store, a few third-party apps and a game if installed, then gather every per-process
   HakiosMetal log (`/var/local/hmetal/`) and group `refused:` / `front end refused` lines by reason and function.
5. Match the groups to problem 2's categories and to the sweep lists in `$P/research/gpu17/`. Also log any call to the
   indirect selectors in problem 3 (add a one-line trace if they are not reachable yet) to find out whether anything
   uses them.
6. Checkpoint a ranked table: reason, processes, refusals per minute, user-visible effect, estimated cost.

### Part 3: fix what is reached (gated on part 2)

7. In order of reach. Each fix gets a host regression test (`upstream/tools/kernels/*.ll` or an e2e case), host suites
   green on A635 + A620, mosaic 16/16, and a recount on the phone.
   - Feedback loops / sample-and-store: the A620 has no Apple-style tile memory access; implement through a
     framebuffer-fetch path or a pass split, whichever the live shaders allow.
   - Depth-only / stencil-only reads: views of the depth-stencil texture's planes.
   - Indirect draws/dispatches: only if part 2 found a caller.
8. Anything large (argument buffer tier 2, tessellation) gets sized and proposed as its own task instead.

### Part 4: GPU-24 leftovers

9. **2D array ENOMEMs.** Find the limit that fails (texture layout / pool code), what `mediaanalysisd` asks for (size,
   slices, format), and whether those allocations should succeed. Respect SYS-13's pool finding (peak 773 of 920 MB
   under stacked use): no fix that just takes more of the pool without a cap.
10. **Live Text Accurate stage 2.** Find which daemon stage 2 talks to and where it hangs (oslog, `sample`/stackshot).
    If it is not GPU work, record the finding and propose its own task.

## Done when

- Maps: 0 stencil refusals and the dropped draws visible (screenshots), merged.
- Part 2 table checkpointed; every entry fixed, refused on purpose with a reason, or moved to a named task.
- The ENOMEM cause fixed or explained; Live Text Accurate's hang diagnosed and placed.
- No v4 bench regression (`pa fpsbench`), 10-minute smoke clean.

## Stop and report if

- Running stencil-enabled draws without a stencil attachment changes Maps' picture in a way that looks wrong (it would
  mean Maps relies on another behaviour).
- A fix needs a translator change that alters already-cached CoreAnimation shaders (the cache key must change; check
  with the prewarm run before merging).
- Part 2 finds nothing user-visible beyond Maps: stop after part 1 and part 4 with the table.
- GPU-26 is editing the same compiler code at the same time: coordinate before merging.

## Result log

### Report: Part 1, Part 2 Triage Table, and Part 4 Diagnosis/Fix (2026-12-10, `task/GPU-27`)

#### Part 1: Metal-spec stencil / depth no-op without attachment
- `phone/hmetal/upstream/src/render.cpp`: When `st.enabled && pass.stencil == nullptr` or `depthTest && pass.depth == nullptr`, HakiosMetal now runs the draw with the missing test disabled (`stencilOn` / `depthOn`) and emits a one-time notice per pipeline via `noticeOnce(&program, 0x100u, 0/1, ...)` instead of refusing the draw, matching the Metal specification (invalid compare/stencil-op enum values are still refused).
- Host regression test `stencil_and_depth_without_attachment_match_disabled_draws` in `render_test.cpp` (plus updated `probe.cpp` control test): **435/435 + 18/18 + 221/221** PASS on both A635 and A620.
- Phone verification (overlay `GPU-27`, `task_GPU-27-c71302ae68`): `hakios-metal-probe` passed `depth test with no depth attachment runs disabled` (`203 us, FAULTS 0`), `mosaic.sh` passed **16/16** exact (`HM_GMEM=0` & `HM_GMEM=auto`), Maps standard & satellite pan/zoom logged **0 refusals** (note: GPU-13 had already cleared Maps' 4x MSAA Depth32Float_Stencil8 fallback; Part 1 closes the underlying Metal-spec gap for any attachment-less stencil/depth pass).

#### Part 2: Live-app refusal triage table
Exercised `Maps`, `Google Maps`, `Photos` (`MobileSlideShow`), `Safari` + `WebKit.GPU`, `Camera`, `Weather`, `Notes`, `App Store`, `SpringBoard`, and `backboardd`, and audited every `/var/local/hmetal/log/*.log` and `/var/local/hmetal/ca/*.log` file on device. Indirect draws (`drawPrimitives:indirectBuffer:`, `drawIndexedPrimitives:...indirectBuffer:`) and indirect compute dispatches (`dispatchThreadgroupsWithIndirectBuffer:`) are **already implemented** in core (`render.cpp`/`compute.cpp`) and `HakiosMetalCA.m`; `executeCommandsInBuffer:` and `drawPatches:` already log refusals if called and had **0 callers**.

| Rank | Reason / Category | Process(es) & Shader(s) | Live Rate | GPU-17 Category | User-Visible Effect | Action / Sizing |
|---|---|---|---|---|---|---|
| 1 | 2DArray texture ENOMEMs hitting 320 MB per-client cap (`1x14x132 RGBA32F` 2.16 MB, `12x12x360 RGBA16F` 2.95 MB, `16x32x66 RGBA16F` 1.08 MB, etc.) | `mediaanalysisd-service` (MPS/Espresso CNNs) | 49,634 total (49,138 on `1x14` alone); crash-trips to SweetMetal2 | Pool / layout bloat (`64*cpp` pitchalign vs 4 KB `ARRAY_PITCH`) | Background Photos analysis OOMs and falls back to SweetMetal2 | **Fixed in Part 4a** (compact 64 B linear pitch for narrow single-level non-RT 2DArray/3D cuts slice size 1.5x–5x without raising pool cap) |
| 2 | `addresses texture 18: the tables hold 16 (0 to 15)` | `mediaserverd` (`AppleCVAPhoto` `compositeLightmap` compute) | 1x per `mediaserverd` start | Texture table size (`kMaxTextureSlots = 16`) | None (Portrait Mode depth lighting not used on Pixel 5) | Refused on purpose for now; optional follow-up (~0.5 d, bumps stage cache ABI to raise table to 32) |
| 3 | `a load at an offset into a local that holds a pointer which does not name one of its members` | `mediaserverd` (`NRFV3` `FusionVert + FuseLumaTopBand_Frag`) | 1x per `mediaserverd` start | Argument buffers / local pointer-struct | None (Deep Fusion multi-frame burst ISP unused on `/dev/redwood-camera`) | Refused on purpose; sized as part of future Tier-2 argbuf task if ever needed |
| 4 | `an IOSurface texture needs an MTLTextureDescriptor and a surface` | `PosterBoard` | 92 historical | N/A (caller passes nil IOSurface) | None | Proper API refusal |
| 5 | Historical (already fixed in prior tasks): `air.render_target uint` (`Spotify`, GPU-14), `depth store action 2` (`Measure`, GPU-16), `bitcast of non-pointer` (`Google Maps`, GPU-21) | `Spotify`, `Measure`, `maps` | 0 today | Fixed | None | Already resolved |
| 6 | Feedback loops / depth-stencil-only reads / indirect command buffers (`executeCommandsInBuffer:`) / tessellation (`drawPatches:`) | All exercised apps (`backboardd`, `SpringBoard`, `Maps`, `Google Maps`, `Photos`, `Safari`, `Camera`, `Weather`, `Notes`, `App Store`) | **0** | GPU-17 sweep | None reached in live apps | Stop after Parts 1 & 4 per task rule; zero CA shader cache key churn |

#### Part 4: GPU-24 leftovers
1. **2D array ENOMEMs (`mediaanalysisd-service`, 49,634 refusals):**
   - **Root cause:** Adreno A620 hardware `TEX_CONST_3_ARRAY_PITCH` has a fixed 4096-byte minimum granularity (`>> 12`), which cannot go below 4 KB/slice. However, `texture.cpp` forced `pitchalign = log2(cpp)` (`64 * cpp` = 512 B for `RGBA16Float`, 1024 B for `RGBA32Float`) on ALL linear textures. For narrow MPS/Espresso tensors (`1x14 RGBA32Float x 132`), `14 * 1024 = 14,336 B -> 16 KB/slice` (2.16 MB) instead of `14 * 64 = 896 B -> 4 KB/slice` (528 KB — **4x bloat**!). That 2x–5x bloat pushed `mediaanalysisd-service` into `kern.sweet_gpu_cap_mb = 320`, causing 49,634 ENOMEM refusals and a crash-trip to SweetMetal2.
   - **Fix (`phone/hmetal/upstream/src/texture.cpp`):** For single-level, non-render-target, uncompressed linear `2DArray`/`3D` textures where 64-byte pitch (`PITCHALIGN = 0`, legal on A6xx TP and IBO per `fd6_layout.c:180-182`) saves at least one 4096-byte page per slice, use 64-byte pitch and compute exact `pitchAlign_` (`0..log2(cpp)`). Respects SYS-13's 920 MB pool and 320 MB cap (shrinks allocations 1.5x–5x).
   - **Verified:** Host test `narrow_2d_array_uses_64_byte_pitch_to_avoid_slice_bloat` PASS; live A620 `hakios-metal-probe` `tex_fill_arr` (288/288, 0 faults) and `tex_fill_3d` (192/192, 0 faults) PASS; live Metal API check: `1x14x132 RGBA32F` 2,162,688 -> **540,672 B** (4x), `12x12x360 RGBA16F` 2,949,120 -> **1,474,560 B** (2x), `16x32x66 RGBA16F` 1,081,344 -> **270,336 B** (4x), `1x18x128 RGBA32F` 2,621,440 -> **524,288 B** (5x), plus `VNRecognizeTextRequest` Accurate + `VNClassifyImageRequest` GPU PASS (`'HELLO PIXEL 5 TEST'`, `'document'` 0.979, 0 refusals).
2. **Live Text Accurate stage 2 hang:**
   - **Root cause (NOT a GPU bug):** `pstack` + `pstack-sym.py` on hung `VNRecognizeTextRequest` Accurate (`cpuOnly=0`, `usesLanguageCorrection=YES`) caught thread 13 blocked in `CRNeuralTextRecognizer` -> `CRCTCCVNLPTextDecoder` -> `CRLanguageResources createWordLanguageModel:type:` -> `_LMLanguageModelCreate` -> `_LDEnumerateAssetDataItems` -> `DDSMobileAssetv2Provider` -> `MAAssetQuery queryMetaDataSync` -> `MAXpcManager sendSync:` -> `_xpc_connection_send_message_with_reply_sync` waiting on **`mobileassetd`**. When `mobileassetd` is busy (e.g. post-boot catalog/location XPC scan, observed burning 51.7 s CPU), both CPU and GPU callers stall identically.
   - **Verified:** Once `mobileassetd` is idle (or with `usesLanguageCorrection=NO`), Live Text Accurate completes cleanly end-to-end on Adreno 620 GPU with **0 HakiosMetal refusals**: `'HELLO PIXEL 5 TEST' (conf=0.500)` in 7 s GPU vs 5 s CPU. Proposed non-GPU follow-up if needed: investigate `mobileassetd` post-boot XPC stall (`LocationStateRelay` -> `_CLCopyTechnologiesInUse` synchronous XPC).

#### Benchmark & Regression Gate
- `pa fpsbench gpu27-v4` (post-overlay backboardd restart, 0 dropped, 0 incomplete): `pages` 83.3% (6 stalls), `open` 74.5%, `close` 95.5% (0 hitches), `open2` 55.6%, `settings` 98.1% (0.0% gpu>vs), `close2` 96.2% (0 stalls), `cc` 84.5%, `GPU ms/frame` 5.07 ms — parity with GPU-24/GPU-25 baselines, no regression.
- Zero Mesa/compiler changes -> shader cache key unchanged (no prewarm invalidation).

- 2026-12-10 12:43 GPU-27/pi [rtr-0051 (4497E61E)]: Parts 1, 2, 4 complete & verified on task/GPU-27 (f5df2379, built task_GPU-27-c71302ae68): (1) render.cpp runs stencil/depth test without attachment as Metal no-op (noticeOnce per pipeline) + host test; (2) live-app triage across backboardd/SpringBoard/Maps/GoogleMaps/Photos/Safari/Camera/Weather/Notes/AppStore found 0 user-visible translator/draw/indirect refusals (indirect draw/dispatch already implemented; only 2 non-user-visible mediaserverd Portrait/DeepFusion shaders: compositeLightmap tex 18>16, FuseLumaTopBand_Frag argbuf); (3) Part 4a fixed mediaanalysisd-service 49k 2DArray ENOMEM bloat via 64B compact linear pitch for narrow single-level non-RT 2DArray/3D (2x-5x smaller: 1x14x132 RGBA32F 2.16MB->528KB, respects 920MB pool/320MB cap); (4) Part 4b diagnosed Live Text Accurate stage 2 hang as non-GPU synchronous XPC stall in MAXpcManager->mobileassetd (completes on GPU with 0 refusals once mobileassetd idle: 7s GPU vs 5s CPU). Verified: 435/435+18/18+221/221 A635/A620 host, 16/16 mosaic, Maps 0 refusals, probe/Vision GPU PASS, fpsbench gpu27-v4 parity (settings 98.1%, cc 84.5%, 5.07ms/fr, 0 dropped). Ready for Wave 1 integration.
- 2026-12-10 12:58 WAVE1-INT/pi [rtr-0055 (480D9DB8)]: merged: task/GPU-27 (f5df2379) into main (5a7413d4) & applied state/redfin.toml (HakiosMetal 6198a31c); verified on rtr-0055 (625s smoke, 0 panics, 0 new crashes, metal all on hm, Maps 0 refusals, 435+18+221 host + 16/16 mosaic + fpsbench parity)
