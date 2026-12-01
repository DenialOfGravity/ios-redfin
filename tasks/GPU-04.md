# GPU-04: Per-draw GPU cost: slow colour fills, Control Center's blur chain, app-open snapshot passes

| | |
|---|---|
| State | done |
| Owner | GPU-04/claude |
| Branch | `task/GPU-04` (worktree `~/wt/GPU-04`) |
| Priority | tier 1 of 4 (the GPU work after GPU-03's cull fix) |
| Value / complexity | 4/5 / 3/5 |
| Phone use | heavy (hmbench, profiles, v4 bench) |
| Owner needed | no |
| Depends on | GPU-03's HM_CULL fix merged (HakiosMetal ffac7d0edc: the baseline) |
| Related | GPU-01 (profile; closed), GPU-03 (wallpaper stack; GMEM verdict), GPU-02 (bench v4), LOC-03 (gyro: parallax) |
| Kernel changes | none expected (HakiosMetal core + plug-in: `phone/hmetal`) |

## Problem

GPU-01 is closed; its open list and one of its numbers need a home, corrected:

- **Untextured colour fills are slow everywhere.** `hmbench` re-run on rdsp01b (GPU-03, 2026-12-01, HakiosMetal
  46f411aa, 1080x2340 BGRA8 target, 30 frames, GPU ms per frame of a cleared pass + 4 full-screen quads):

  | workload | sysmem | GMEM (HM_GMEM=2) |
  |---|---|---|
  | W2 clear only | 1.1 | 1.0 |
  | W5 4 vertex-colour quads, opaque | 9.1-9.5 | 11.0 |
  | W6 the same, alpha-blended | 9.1 | 9.5-10.9 |
  | W7 4 textured quads, alpha-blended | 7.7-7.9 | 3.5-4.1 |

  A full-screen colour fill costs ~2.2 ms in sysmem *and* in tiles, while a textured blended layer costs ~1.7 ms in
  sysmem and ~0.6 ms in tiles. A fill should be the cheapest draw there is; in tiles it should be nearly free. So it is
  bound by something other than memory (fragment shader codegen, output precision, varyings, raster), and CoreAnimation
  draws such fills everywhere (backgrounds, panels, the dirty-rect fills HM_CULL does not catch).
  *Correction to GPU-01:* its "W7 3.7 ms" was measured in tiles; in sysmem W7 is ~7.7 ms (~1.7 ms a layer).
- **Control Center's blur chain**: ~2.6 full-screen passes a frame (GPU-01 profile, `logs/hmt/gpu01-prof-1201-1500`).
- **The warm app open's one-off 1127x2438 / 1028x2052 passes of 13-33 ms** (the app snapshot).
- Ruled out already (do not retry without new evidence): GMEM for CA's full-screen passes, even covered with no load
  (GPU-03 HM_GMEM_COVERED: every one of ~40 draws replayed in ~38 tiles; Settings gpu p50 4.4 -> 15.4 ms); the
  static-prefix cache (parked until LOC-03 makes parallax real).

## Goal

Lower the GPU time of the draws CoreAnimation makes most, for every screen: fills first, then the CC blur chain, then
the app-open snapshot passes. Pixels identical.

## Steps

1. **Fills**: compare the ir3 code and the state hm emits for `tri_color_fs` (W5) and `tri_tex_fs` (W7), and for CA's
   `fixed_frag_lph_cph` fill variants; candidate causes: full- vs half-precision colour output, varying count and
   interpolation mode, per-sample or other raster state, register footprint / wave occupancy. Quick hmbench A/B per
   candidate (a switch each).
2. **CC blur chain**: profile CC's passes (`tools/agent/prof`), what each pass is (downsample, blur, composite), its
   size and cost; candidate cheaper encodings. Quick checks only.
3. **App-open snapshot passes**: what draws them and why 13-33 ms. Quick checks only.
4. Only for candidates with a clear win in quick checks: full v4 bench A/B(/C), 3 interleaved runs each, pixel check,
   smoke test, default on, merge.

## Done when

- Each of the three areas has a verdict with evidence (fixed, or why not); the fixes that win are default on, merged,
  with v4 bench numbers and zero pixel differences.

## Stop and report if

- A fix needs a change to Apple's binaries or CoreAnimation behaviour (not allowed): report instead.
- Any pixel difference that cannot be explained, or a GPU fault.

## Conclusion (2026-12-01, stopped by the owner after the quick checks)

No change merged as a default: every candidate was measured and either lost or proved moot. What GPU-04 leaves:

| Area | Verdict | Evidence |
|---|---|---|
| CA's plain colour fills | Real but mostly gone already: HM_CULL (GPU-03) culls 431 of 457 opaque fills (584 Mpx in 200 passes); 26 full-screen ones survive. Colour = vertex attribute a3 (Half4), passed through by fixed_vert_lph_spc, constant per draw, alpha 1. | `logs/gpu04/prefix-colours.log`, stage disassembly (`~/wt/gpu04-tools/stagedis`) |
| `HM_FILL2D` (fill -> 2D Clear) | Rejected, kept off: fires and pixels are identical, but slower (pages on-time 74.3 -> 69.8%, gpu p50 8.0 -> 9.5 ms; 1 run each): the converted black base fill is usually culled anyway, and a Clear adds a pass and CCU flushes. | `gpu04-f2d0/1` in `logs/bench-pace.tsv` |
| Image layers via texture prefetch | Rejected: an in-shader `samb` with a bias from a constant costs the same as a prefetch (hmbench W11/W12 vs W7/W10), so a bias-0 variant buys nothing. | hmbench on rdsp01b, task/GPU-04 f3d89e89 |
| CC blur chain (item 2) | Not worth it: blur shaders are 0-2% of draw GPU time in every scene (CC 1.2%). | GPU-01 profile, `prof-an.py` |
| App-open snapshot pass (item 3) | Mostly fixed by GPU-03: the 1127x2438 pass draws the stack twice; 21 of its 35 draws are now culled. Left: one stack copy + 2 `attachment_clear` quads. Not re-timed. | `logs/gpu04/snap.log` |

Corrections to earlier notes: GPU-01's "W7 3.7 ms" was GMEM (sysmem ~7.7 ms); the 32-word fragment class (44-60% of
GPU-01's draw time) is not only plain fills: CA's small image shaders (samb) are 32 words too, and they are the
expensive full-screen layers (2-3 ms each).

Open, moved to **GPU-05**: why CA's full-screen image layers cost 2-3 ms when hmbench's textured layers cost ~1.6 ms
(blended) / ~0.9 ms (opaque); why colour-from-varying/constant shaders (W5/W8) are 1.5-2.4x slower than texture
samplers (W10/W12), memory and wave size ruled out (SP counters: busy without ALU work or RB stalls).

Left in the code (all default off, host tests 403 x 2 green): `HM_FILL2D` (with its first-60 decision notes),
`HM_PREFIX_DUMP` extensions (vertex attribute bytes of untextured draws; small textured stages' words and pushed
constants), hmbench W8-W12 (`tri_cflat_fs`, `tri_texb_fs`). Tools: `tools/agent/prof/stagedis.cpp` (disassembles the phone's `.stage`
cache entries with the local Mesa build) and `tools/agent/prof/perfrun.sh` (GPU counters per hmbench workload).

## Result log
- 2026-12-01 22:07 GPU-04/claude [rdsp01a (0944DF45)]: Item 1 (fills) quick findings, rdsp01b, hmbench W5-W10 on task/GPU-04 (bd8d48c8; W8 constant colour tri_cflat_fs, W9 its blend, W10 textured opaque). Per full-screen layer (minus the 1.1 ms clear), sysmem / GMEM: textured-prefetch opaque 0.9 / 0.6 ms, textured blended 1.6 / 0.6, constant colour 1.5-1.7 / 1.5-1.7, interpolated colour (CA's fill shape) 2.1 / 2.3. Clock verified 625 MHz (RBBM_ALWAYS_COUNT). CA's plain fill shader (from the phone's stage cache, 32 words): (rpt3)bary.f of a float4 colour + (rpt3)cov.f32f16 + end; it runs at 128-wide waves already. Counters: the prefetch-texture layer is RB/CCU-write bound (SP_STALL_RB, RB_STALL_CCU_COLOR_WRITE high, SP mostly emitting); the colour layers keep the SP busy 1.6-2.3x longer with ALU working ~9% and no RB stall: SP-side per-wave cost, not memory, not wave size. GPU-01 profile (pre cull fix): 32-word fragment shaders = 44-60% of stamped draw GPU time in every scene; blur shaders 0-2% (item 2 is small). Candidates: (a) opaque constant-colour rect fills as 2D solid fills (CP_BLIT, as Clear: W2 1.1 ms incl. pass overhead) when the colour is constant across the vertices; (b) a constant-colour shader variant (no bary: saves ~0.6 ms/layer of 2.1). Not yet measured on CA's real draws: whether their colours are constant per draw.
- 2026-12-01 23:17 GPU-04/claude [rdsp01a (0944DF45)]: Fill colours + HM_FILL2D prototype + item 3 first look (rdsp01b). (1) CA's opaque plain fills: colour = vertex attribute a3 (Half4 at offset 32, stride 48), passed through unchanged by fixed_vert_lph_spc (VS output VAR0 reg = attribute input reg; disassembled from the phone's stage cache); constant across vertices in all 457 captured, alpha 1. But HM_CULL (GPU-03 fix) already culls 431/457 (584 Mpx); 26 survive (all full-screen). (2) HM_FILL2D (task/GPU-04 4f445239, default off): a pass opening with such a whole-target fill opens as a Clear (2D solid fill). Fires (16 of 60 full-screen pass openings: opaque black), pixels identical (linear display, home/App Library: only clock/suggestions differ). Quick v4 bench, 1 run each: WORSE, pages on-time 74.3 -> 69.8%, gpu>vs 18 -> 42%, gpu p50 8.0 -> 9.5 ms; settings p50 4.4 -> 4.9. Cause (likely): the black base fill it converts is usually culled anyway under the wallpaper's opaque first layer; converting adds a pass + 2D fill + CCU flushes. Parked (off). (3) Correction: the '32-word' shader class in GPU-01's profile is not only plain fills: single-sample image shaders (samb with a uniform bias, maxReg 1-2) are 32 words too, and they are the expensive full-screen layers (2-3 ms each, e.g. the 1125x2436 ASTC wallpaper image). (4) Item 3: the app-open snapshot pass (1127x2438, 35 draws, 33 ms in GPU-01) draws the whole stack twice; with the cull fix 21 of 35 draws are culled (logs/gpu04/snap.log); left: one stack copy + 2 attachment_clear draws (CA's full-target clear quad, path_blit_vert_lph). Next candidate: image layers via texture prefetch (W7/W10 class: 0.9 ms opaque / 1.6 blended a full-screen layer in sysmem) instead of samb in the shader, e.g. a variant when the bias uniform is 0.
- 2026-12-01 23:31 GPU-04/claude [rdsp01a (0944DF45)]: Image-layer prefetch idea REJECTED by hmbench (task/GPU-04 f3d89e89: W11/W12 = tri_texb_fs, a texture sampled with a bias from a constant -> bary + mov + samb in the shader, exactly CA's image shader shape). GPU ms (4 full-screen layers + clear), sysmem / GMEM, 2 runs: W7 prefetch blended 7.6-7.7 / 4.1-4.3, W11 samb blended 7.6-7.7 / 3.8-4.1, W10 prefetch opaque 4.7-4.8 / 3.5, W12 samb opaque 4.6-4.8 / 3.45-3.57; checksums equal. In-shader samb costs the same as prefetch, so a bias-0 prefetch variant buys nothing; the runtime-bias dump (HM_PREFIX_DUMP fsw_hex/consts, built) not run: moot. Note: the W5/W8 slowness (colour from varyings or constants) vs W10/W12 (any texture sample) stays unexplained; CA's real image layers cost 2-3 ms a full-screen layer vs hmbench's ~1.6 (blended) / ~0.9 (opaque): candidates are the textures themselves (1125x2436 ASTC wallpaper, 1326x1160 BGRA8 layers: size, format, cache misses vs hmbench's 256x256) and the UBWC display target. Next quick check if wanted: hmbench with a full-size BGRA8 and an ASTC texture into a UBWC target.
- 2026-12-01 23:37 GPU-04/claude [rdsp01a (0944DF45)]: merged: task/GPU-04 into main (8ee7ee02). Done: no default changed (HakiosMetal on the phone stays the manifest's ffac7d0edc; state diff no drift). Code: HM_FILL2D (off), HM_PREFIX_DUMP extensions, hmbench W8-W12, tools/agent/prof/stagedis.cpp + perfrun.sh; host tests 403 x 2. No smoke test: nothing on the phone changed by default (the switches are off and the plug-in binary is unchanged); the prototypes ran on the phone without faults. Open questions -> GPU-05.
