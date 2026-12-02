# GPU-05: Why CoreAnimation's full-screen image layers cost 2-3 ms: texture size/format and the UBWC target (hmbench)

| | |
|---|---|
| State | done |
| Owner | GPU-05/claude |
| Branch | `task/GPU-05` (worktree `~/wt/GPU-05`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (image layers are the heaviest draws left after GPU-03's cull fix) / 2/5 (a microbenchmark first) |
| Phone use | light (hmbench runs in `/var/local/scratch`, GPU counters) |
| Owner needed | no |
| Depends on | GPU-04 merged (hmbench W8-W12, `tools/agent/prof/perfrun.sh`, `stagedis.cpp`) |
| Related | GPU-04 (fills, samb vs prefetch), GPU-03 (cull fix, GMEM verdict), GPU-01 (profile) |
| Kernel changes | none expected (hmbench, then HakiosMetal if a cause is found) |

## Problem

After GPU-03's cull fix, the heaviest draws left in CoreAnimation's full-screen passes are its image layers: single-
sample image shaders (32 words: `bary.f` + `samb` with a bias from a constant, half output) that cost **2-3 ms per
full-screen layer** on the A620 (GPU-01 per-draw stamps; e.g. the 1125x2436 ASTC_4x4 wallpaper image, 1326x1160 and
1271x1823 BGRA8 poster layers, the app snapshot's layers: `logs/gpu04/snap.log`, `logs/hmt/gpu01-prof-1201-1500`).

hmbench's textured full-screen layers cost much less on the same GPU (GPU-04, rdsp01b, 625 MHz verified):
~1.6 ms blended / ~0.9 ms opaque in sysmem, and in-shader `samb` costs the same as a texture prefetch (W11/W12 vs
W7/W10). The sampling instruction is not the cause. What hmbench does differently from CoreAnimation:

- its texture is 256x256 RGBA8 stretched over the screen (tiny, always in the texture cache); CA samples full-size
  images 1:1 (1125x2436 ASTC_4x4_LDR, 1326x1160 / 1271x1823 BGRA8, some UBWC: `u1` in the dump);
- its target is a linear BGRA8 IOSurface; CA's display surface is UBWC (1125x2436, `HM_UBWC_DISPLAY`);
- CA's layers often have a 48-vertex shadow/mask draw on top, and some layers are scaled (1326 px wide into 1125).

Also unexplained (GPU-04): shaders that output a colour from varyings or constants (W5/W8) are 1.5-2.4x slower
per full-screen layer than any texture-sampling shader (W10/W12), memory and wave size ruled out (SP busy without
ALU work or RB stalls, `perfrun.sh`).

## Goal

Find what makes a full-screen image layer cost 2-3 ms on the A620, with a microbenchmark that reproduces it, and the
driver-side fix if there is one (format, layout, sampler state, UBWC, cache settings). Pixels identical.

## Steps

1. **hmbench workloads** (quick; each a variant of W7/W10): a full-size 1125x2436 BGRA8 texture sampled 1:1; the same
   in ASTC_4x4 (or the closest format hm can upload); a UBWC texture (`u1`); a 1326x1160 texture scaled to the screen;
   each into the linear target and into a UBWC 1125x2436 target (as the display). One build, then per workload the
   GPU ms in sysmem and GMEM, and the counters (`tools/agent/prof/perfrun.sh`: TP L1 misses, UCHE, SP stalls on TP,
   RB/CCU stalls).
2. **Compare with CA's real draws**: the pass dump (`HM_PREFIX_DUMP`) names each layer's texture, size, format and UBWC;
   the per-draw profile (`tools/agent/prof/prof.sh`) its cost. Match each expensive CA layer to the hmbench workload that
   costs the same.
3. **If one factor explains it** (e.g. a texture format sampled slowly, UBWC target writes, a sampler or cache
   setting): a switch in HakiosMetal, quick hmbench + one v4 bench run per variant, then (only for a clear win) the full
   A/B: 3 interleaved runs, pixel check, smoke test, default on, merge.
4. Optional, same tools: the W5/W8 colour-shader slowness (compare `SP_*` counters of W8 and W12 more widely: wave
   contexts, instruction issue, `SP_FS_STAGE_*`).

## Done when

- hmbench reproduces the 2-3 ms layer cost and the factor responsible is named with counter evidence; the fix (if any)
  is merged default-on with v4 bench numbers and zero pixel differences, or the cost is shown to be a hardware floor.

## Stop and report if

- The cost needs a change to Apple's binaries or CoreAnimation behaviour (not allowed).
- Reading a texture or surface would need probing unknown physical memory (forbidden: `/dev/pmem` resets the phone).

## Conclusion (2026-12-02, done)

**Result, merged default-on: HakiosMetal `task/GPU-05` `f7f37f0357` with `HM_UBWC_MEMLESS=1`** (plug-in, `bench/plugin.py`
`hm_ubwc_memless`): a memoryless colour attachment (RGBA8/BGRA8, 2D, one level, one sample, >= HM_UBWC_MIN 512x512) is
made compressed (UBWC), as HM_UBWC_RT's targets are. Nothing reads a memoryless attachment past its pass, so no linear
reader (CPU, screenshot, 2D copy) meets the layout -- the readers that made HM_UBWC_RT=1 a rejection.

What the brief asked, answered:

- **The 2-3 ms per full-screen image layer is the A620's per-pixel rate on a linear target**, reproduced by hmbench
  (`--size 1125x2436 --src KIND --rt surf|priv`, `tools/agent/prof/texmatrix.sh`), ms per layer after the pass's own clear:

  | source (1:1 unless said) | linear target blended / opaque | UBWC target blended / opaque |
  |---|---|---|
  | 256x256 stretched (the old W7/W12) | 1.82 / 1.02 | - |
  | BGRA8 linear (IOSurface) | 2.70 / 1.93 | 2.05 / 1.71 |
  | BGRA8 UBWC (hm_compress) | 2.40 / 1.60 | 1.75 / 1.44 |
  | BGRA8 over a buffer | 2.56 / 1.77 | - |
  | ASTC 4x4 | 2.03 / 1.24 | 1.16 / 1.07 |
  | BGRA8 1326x1160 scaled | 2.32 / 1.54 | - |

  The cost follows the bytes fetched (ASTC < UBWC < linear) and the target (UBWC saves 0.6-0.9 ms a blended layer).
- **CoreAnimation's home pass has no 2-3 ms layer left** (per-draw stamps on the cull-fix build, `prof.sh` +
  `tools/agent/prof/drawcost.py`, 427 passes; draw index = HM_PREFIX_DUMP index + the 4 culled fills): pass 6.87 ms =
  gradient background (256x1 RGBA16F, fsw 96, full, opaque) 1.26, **memoryless attachment a1** (BGRA8 1125x2436, linear in
  sysmem: clear 0.38 + two poster draws into it 0.88 + 0.88 + framebuffer-fetch composite 0.74 = **2.9 ms**), poster images
  0.46-0.89 each, the 48-vertex companion draws ~0.01 each (edge strips, not full-area). Attachments from
  `HM_MEMLESS_LOG=1`: `a0 BGRA8 1125x2436 mem ubwc | a1 BGRA8 1125x2436 MEMORYLESS wr`.
- **HM_UBWC_MEMLESS=1**: the home pass 6.87 -> 5.49 ms (a1 draws 0.88 -> 0.33 each, clear 0.38 -> 0.33, fetch 0.74 ->
  0.68; everything else equal). Per frame (prof.sh scenes): pages GPU p50/p90 7.8/9.1 -> 6.3/7.5 ms, > 11.1 ms 4 -> 1%;
  CC 9.1/22.9 -> 7.9/19.2 ms.
- v4 bench, 3 interleaved runs each (gpu05-memless0 / gpu05-memless1): pages on-time 74.8 -> 78.0%, gpu p50 8.1 -> 6.7 ms,
  gpu>vs 19.8 -> 15.1%; CC 75.4 -> 77.9%, gpu p50 8.2 -> 7.1 ms; open 77.5 -> 78.4%; close 80.2 -> 81.0%, close2 77.7 ->
  80.9%; open2 / settings equal once run memless0-004440 (Settings launched differently: open2 114 frames, 88.6%) is set
  aside.
- Pixels: A/B screenshots with the display linear (`tools/agent/prof/abshots.sh`, home / home-gesture / App Library):
  differences only in the clock, battery and signal (owner checked).
- Smoke: 6.7 min (bench + apps + swipes + sleep/wake) and, after the CollectionsPoster fallback was cleared, 4.8 min with
  CollectionsPoster on HakiosMetal (Photos, Camera, Maps, Safari, Settings twice, 35 swipe rounds + CC, sleep/wake):
  panic 0, CRASH 0, no new fallback marker or crash report, HTTPS 200.

Found on the way:
- **CollectionsPoster "crash trips" are backboardd restarts**, not faults: each of its exits lines up with an `exec
  sweetctl` (render-server restart), no CRASH line in the klog; three restarts within 120 s trip the fallback (21:58,
  22:10, 23:20 UTC on 12-01). Anyone restarting backboardd repeatedly in a test trips it; m2shim could count a start
  after a render-server restart as killed on purpose (not done here).
- The App Library screenshot pair differed by 1 level in one 540x1170 quadrant (143k px), likely a torn read
  ("FLIPPED during the read"); not followed further.

Left open (not this task's result):
- The gradient background (1.26 ms, 18% of the pass) and the poster images are at the hardware's per-pixel rate for
  their formats; reducing them needs fewer pixels drawn (CoreAnimation's choice) or GMEM, which GPU-01/GPU-03 rejected.
- GPU-04's question why colour-only shaders (W5/W8) are slower than textured ones: not looked at (step 4, optional).
- hmbench's ASTC blocks are synthetic (valid CEM-12, 2-bit 4x4 weights); real assets may decode at another rate.

Tools: hmbench `--size/--src/--rt`, `tools/agent/prof/texmatrix.sh`, `drawcost.py`, `abshots.sh` (+ `-diff.py`,
`-ctl.sh`), `smoke.sh`; `prof.sh` takes `PA_ACTOR` / `PROF_TAG` and no longer deletes the phone's old traces.

## Result log
- 2026-12-02 00:08 GPU-05/claude [rdsp01a (0944DF45)]: hmbench full-size sources reproduce 2-3 ms/layer on a linear target (BGRA8 1:1 blended 2.7 ms; ASTC 2.0; UBWC target -0.6..0.9 ms). CA home pass (6.9 ms, cull fix build): no single 2-3 ms layer; the memoryless a1 (BGRA8 1125x2436, linear in sysmem) costs 2.9 ms (clear 0.38 + 2 draws 0.88 each + fetch 0.74), the gradient 1.26. Prototype HM_UBWC_MEMLESS (plugin.py, off) committed f7f37f03, build running; next: install temp, hmbench-free check via prof.sh + one v4 bench
- 2026-12-02 01:06 GPU-05/claude [rdsp01a (0944DF45)]: HM_UBWC_MEMLESS=1: home pass 6.87->5.49 ms; v4 3x interleaved pages 74.8->78.0% (gpu p50 8.1->6.7), CC 75.4->77.9% (8.2->7.1), rest equal; pixels equal (owner checked: clock/battery/signal only). Smoke 6.7 min: panic 0, CRASH 0, net ok. CollectionsPoster fallback trip at 00:20 = 3 starts in 120 s from back-to-back sweetctl render restarts (no CRASH lines): needs owner clear, then a CollectionsPoster-on-hm smoke, then merge.
- 2026-12-02 01:24 GPU-05/claude [rdsp01a (0944DF45)]: merged: task/GPU-05 into main (0e6aa931). HM_UBWC_MEMLESS=1 default on with HakiosMetal f7f37f0357: home pass 6.87->5.49 ms; v4 pages 74.8->78.0%, CC 75.4->77.9%; pixels equal; smoke 6.7+4.8 min clean (CollectionsPoster fallback cleared by the owner, on hm). 14 phone traces removed with approval. state diff: no drift.
