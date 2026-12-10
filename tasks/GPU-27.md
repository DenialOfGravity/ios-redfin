# GPU-27: Shader translator and draw coverage: Maps stencil refusals, feedback loops, depth/stencil reads, indirect draws, GPU-24 leftovers

| | |
|---|---|
| State | doing |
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
- 2026-12-10 12:43 GPU-27/pi [rtr-0051 (4497E61E)]: Parts 1, 2, 4 complete & verified on task/GPU-27 (f5df2379, built task_GPU-27-c71302ae68): (1) render.cpp runs stencil/depth test without attachment as Metal no-op (noticeOnce per pipeline) + host test; (2) live-app triage across backboardd/SpringBoard/Maps/GoogleMaps/Photos/Safari/Camera/Weather/Notes/AppStore found 0 user-visible translator/draw/indirect refusals (indirect draw/dispatch already implemented; only 2 non-user-visible mediaserverd Portrait/DeepFusion shaders: compositeLightmap tex 18>16, FuseLumaTopBand_Frag argbuf); (3) Part 4a fixed mediaanalysisd-service 49k 2DArray ENOMEM bloat via 64B compact linear pitch for narrow single-level non-RT 2DArray/3D (2x-5x smaller: 1x14x132 RGBA32F 2.16MB->528KB, respects 920MB pool/320MB cap); (4) Part 4b diagnosed Live Text Accurate stage 2 hang as non-GPU synchronous XPC stall in MAXpcManager->mobileassetd (completes on GPU with 0 refusals once mobileassetd idle: 7s GPU vs 5s CPU). Verified: 435/435+18/18+221/221 A635/A620 host, 16/16 mosaic, Maps 0 refusals, probe/Vision GPU PASS, fpsbench gpu27-v4 parity (settings 98.1%, cc 84.5%, 5.07ms/fr, 0 dropped). Ready for Wave 1 integration.
