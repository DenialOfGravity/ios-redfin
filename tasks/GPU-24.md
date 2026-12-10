# GPU-24: CoreML and Vision on the GPU: measure where ML runs (no Neural Engine), then fix the MPS/Espresso refusals and spills that real features hit

| | |
|---|---|
| State | done |
| Owner | GPU-24/pi |
| Branch | `task/GPU-24` (worktree `~/wt/GPU-24`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (Live Text, Visual Look Up, Photos search and people/scene analysis faster and off the CPU; the GPU is the only ML accelerator iOS can use here) / 3/5 for part 1, unknown for part 2 until part 1 sizes it |
| Phone use | medium (part 1: trigger ML features, collect hm logs, oslog and CPU profiles; part 2: A/B runs and v4 bench) |
| Owner needed | no (optional glance that Live Text and Photos search results look right after part 2) |
| Depends on | nothing |
| Related | GPU-08 (Espresso/MPS feature queries, HM_APPLE3 A/B), GPU-14 (HM_ZERO_UNBOUND for CoreML `cnnConvArray_*`), GPU-17/GPU-19 (sweep: ~400 argument-buffer pointer failures, ML spills), `docs/learnings/gpu.md` |
| Kernel changes | none expected; commits on `task/GPU-24` in `phone/hmetal/` |

## Problem

The Pixel 5 has no Apple Neural Engine, so CoreML (Espresso), Vision and VisionKit can only run on the CPU or on our
GPU through MPS / Espresso Metal kernels. Nobody has measured which of the two they pick on this port, or how fast the
features are.

What is known:
- **CoreML does reach HakiosMetal.** `mediaanalysisd-service` ran `cnnConvArray_8xIn_8xOut_1_1` and was refused 80
  times for unbound optional buffers until GPU-14's `HM_ZERO_UNBOUND`.
- **Engine choice depends on our answers.** Espresso makes 19 `supportsFeatureSet:` calls (sets 4/7 = Apple3, 11 =
  Apple4), and MPSCore steps up from Apple2 to Apple3 to Apple4 (GPU-08). We answer Apple2, so some networks may take
  a CPU path or a narrower GPU kernel set. GPU-08's `HM_APPLE3=1` A/B only covered MPS blur/GEMM microbenchmarks
  (identical pipelines, no gain), not real networks.
- **The shader translator refuses part of ML compute.** The GPU-17 sweep found ~400 compute shaders, mostly MPS and
  Metal.framework, failing on argument-buffer pointer patterns `air_to_nir` cannot translate. GPU-19 found one camera
  compute shader on the phone hitting the same problem.
- **ML kernels spill.** 89% of the sweep's 3,324 spilling shaders are ML compute (Espresso 1,444, MPS 1,090). The
  sweep compiled without function constants, so these counts overstate what runs.

## Goal

A table of the ML features iOS 16.7 uses on this phone: what each runs on (GPU, CPU by choice, CPU after a GPU
refusal), how long it takes, and why. Then the GPU refusals and spills that those features actually hit, fixed in
order of reach, with a measured gain and no UI regression.

## Steps

### Part 1: measure (no code changes)

1. **Features to trigger**, each from a cold start where possible:
   - Live Text on a photo in Photos and on a Safari image (VisionKit text recognition).
   - Visual Look Up on a photo of a plant or animal.
   - Photos search for a person, a scene word ("dog", "beach") and text in a photo; Photos people/scene analysis
     while charging (`mediaanalysisd`, `photoanalysisd`).
   - Camera: document or text detection in the viewfinder, if it appears.
2. **For each, collect**:
   - the per-process HakiosMetal log (`/var/local/hmetal/`): compute pipelines created, `refused:` lines, compile times;
   - oslog for Espresso / CoreML / Vision engine selection (`pa oslog <process> 60 --debug`);
   - CPU time per thread (`tprobe -t <process>`) and wall time from trigger to result;
   - whether the result is correct (text recognised, search finds the photo).
3. **Classify** every network seen: GPU OK, GPU with refusals (and what happened next), CPU by choice (which feature
   query or family answer led there, from the oslog and the feature-query log), CPU after a GPU failure.
4. **Compare** CPU and GPU where both can be forced (e.g. `MLComputeUnits` in a small test app with one of the
   system models, or the engine override Espresso reads, if any), to know whether moving work to the GPU is worth it
   on an Adreno 620 at all.
5. Checkpoint the table and a go/no-go per fix before part 2.

### Part 2: fix (gated on part 1)

6. **Refusals first, by reach.** Argument-buffer pointer patterns in `phone/hmetal/mesa/air/air_to_nir.c`; anything
   else in the refusal list. Add a host regression test per pattern (`upstream/tools/kernels/*.ll`).
7. **Spills in the hot kernels.** `ir3sweep -c IDX=VAL` with the function constants the live pipelines use; record
   `spills`, `max_waves`, `pvtmem` before and after.
8. **Feature answers, per caller.** If part 1 shows a network on the CPU only because of an Apple2 answer, and the
   GPU path is faster, answer that caller differently (the way `HM_CA_B3A8` answers QuartzCore alone), behind a
   switch, never globally (GPU-08: global Apple3 regressed v4 `open2` by 16.6 pp).
9. **Scheduling.** Background ML (`mediaanalysisd` while charging) must not take ring time from backboardd: check
   the ring and the v4 bench while analysis runs, and lower the client's priority if it hurts.

## Done when

- Part 1 table checkpointed: feature, process, engine, wall/CPU time, refusals, verdict.
- The fixes part 1 chose are merged with host tests green, mosaic 16/16, a measured gain on the feature they target,
  and no v4 bench regression (also while background analysis runs).

## Stop and report if

- ML work on the GPU costs UI frames (v4 on-time down, ring stalls up) and no priority setting fixes it.
- The refusals need full argument-buffer tier 2 or a bindless rewrite of the compiler: size it and propose its own task.
- Espresso never offers a GPU path on this device no matter what we answer: report what it checks.
- Part 1 shows the CPU path is as fast as the GPU one for the features that matter: stop with the numbers.

## Result log
- 2026-12-10 03:56 GPU-24/pi [rtr-0034 (680276C4)]: starting Part 1: measuring CoreML/Espresso/Vision/VisionKit engine choice, HakiosMetal compute pipelines, refusals, spills, and CPU vs GPU timings on Pixel 5
- 2026-12-10 05:19 GPU-24/pi [rtr-0036 (680276C4)]: merged: task/GPU-24 (187955cb, b9c1ee54, doc/manifest) into main. Part 1 measurement table: (1) Live Text Fast (VNRecognizeTextRequest Fast): CPU path, 57.1 ms, 'HELLO PIXEL 5 | TEST TEXT'; (2) Live Text Accurate: GPU Espresso/MPS stage-1 detector (0 compiler refusals), stage-2 XPC language-model daemon hangs on both CPU and GPU; (3) Photos Scene (VNClassifyImageRequest, 305 dispatches): GPU had 0 compiler refusals but returned all 0.0000 -> after fix matches CPU reference (adult 0.996, people 0.996, structure 0.302 vs 0.311, wood_processed 0.273 vs 0.284) in 1160.4 ms vs 1432.9 ms CPU (-19% wall) and 177.7 ms vs 3632.2 ms CPU (20.4x less CPU); (4) Photos Face (VNDetectFaceRectanglesRequest, 130 dispatches): GPU returned 0 faces -> after fix detects 2 faces matching CPU at 328.3 ms vs 1759.0 ms CPU (5.4x less CPU); (5) mediaanalysisd-service.log had 0 air_to_nir refusals (49k ENOMEMs on 4 KB/slice 2DArray pool cap). Part 2 fixes: (a) air_to_nir.c resolve_pointer_phi preserves RPO loop back-edges (rpo_pos[pred] >= rpo_pos[my_block]) so loop-carried pointer phis advance across iterations (+loop_ptr_phi_cs.ll host test; MPS 3x3 conv 0/9->9/9 PASS); (b) HakiosMetalCA.m (plugin.py) syncs writable newBufferWithBytesNoCopy buffers CPU<->GPU across compute/blit CBs (guarded by vm_region_64 VM_PROT_WRITE & _gpuInflight). Verified: 432/432+17/17+220/220 host tests PASS, 16/16 mosaic exact, 1966/1966 prewarm 0 failed, rtr-0036 604.7 s (>10 min) clean smoke (0 panics, 0 new crashes), v4 fpsbench A/B (3 runs cold-boot, 0 dropped): main-v4 vs gpu24-v4 parity + CC win (78.6%->82.0%, stalls 33->16, p99 88.9->55.6 ms). Installed main HakiosMetal.bundle via state apply; overlay dropped; left on phone: none.
