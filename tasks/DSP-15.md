# DSP-15: Draw rotated framebuffers straight into the display surface (no turn copies)

| | |
|---|---|
| State | done |
| Owner | DSP-15/mcp |
| Branch | `task/DSP-15` (worktree `~/wt/DSP-15`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (CC/NC and every landscape frame lose ~10 ms of GPU) / 4/5 |
| Phone use | light (overlay deploy + one profiled landscape session) |
| Owner needed | yes (final visual check in landscape) |
| Depends on | DSP-14 |
| Related | DSP-14, GPU-01 (GPU-bound full-screen frames) |
| Kernel changes | none expected |

## Problem

In landscape, CoreAnimation renders into textures with `MTLTextureDescriptor.rotation` 1..3 over the portrait display
IOSurface. The plug-in draws into a separate landscape texture (`drawn`) and lays it into the surface with a full-screen
2D rotated blit (`hakiosTurnInto`) at commit. HM_ROTFIX also turns the surface back before a pass that loads, and since
DSP-14 a texture bound for sampling over the same surface first turns the pending framebuffer (`hakiosFlushTurnedSurface`).

Evidence (DSP-14, HM_PROF=2, owner session 2026-12-07 21:54, rdsp14b + HakiosMetal 8b196ffc, HDR10 video in QuickLook):
- video alone 57-71 fps; with CC/NC over it 22-29 fps, GPU 96-99% busy at 625 MHz
- backboardd GPU per frame 35-38 ms (passes' stamps), of which the turn copies are 8-9 ms: 3.8 full-screen copies a
  frame x 2.1 ms (one per backdrop that samples the framebuffer, plus the commit turn)
- the rest: landscape BGRA8 composition 13.5-22 ms (~29 draws), RGBA16F full-screen pass 4.6 ms, an unidentified
  120x68-group compute dispatch 4.4 ms (not p010: p010_rb is active), blur downsamples ~3 ms, 127-144 WFIs a frame
- learning hmetal: on AGX the rotation rotates rasterization while sampling reads the unrotated surface.

## Goal

Rotate like the hardware: rasterize straight into the upright IOSurface with the rotation applied in the driver, so a
landscape frame costs no turn copies and the surface is always current for sampling. Remove the drawn texture, the
commit turn, the HM_ROTFIX reverse turn and the flush-before-sampling path once the direct path is verified.

## Steps

1. Read the turned-texture path: plugin.py `HM_B3A8_ROT_EDITS`, hmv4 `HM_ROTFIX`, `HM_DSP14_EDITS`; core
   `render.cpp` viewport/scissor and `rotate2d` blits; `pa learnings hmetal`.
2. Core: a render pass with a rotation over its colour attachments. Quarter/half turn of clip-space position in a
   vertex-stage epilogue, viewport and scissor rectangles mapped into surface space, fragment position reads
   (`air.position`) and derivatives (dFdx/dFdy swap for quarter turns) mapped back so shaders see landscape
   coordinates; clears, loads and stores unchanged.
3. Host tests for rotation 1, 2 and 3: the same draws into a rotated target must equal drawn + turned output bit for
   bit (blending, scissor, viewport, fragment position, derivatives, partial-viewport CA passes).
4. Plug-in: a rotated texture over the display surface becomes the surface itself with the pass rotation; keep the turn
   path behind `HM_ROT_DIRECT=0` for A/B and rollback (default 1 once verified, in the same merge).
5. Optional while profiling: fix the HM_PROF>=2 pace crash (hm_pf_done keeps a raw deferred-queue pointer; learning
   hmetal) so the profile can stay on for a whole session.
6. Phone: overlay deploy, then the DSP-14 session (video 15 s, CC x2, NC x2, portrait and back) with HM_PROF=2:
   compare per-pass times and fps; visual checks of the CC slider, CC close, NC card corners, rotation transitions.
7. If time allows: identify the 120x68 compute dispatch (4.4 ms a frame with CC/NC over HDR10).

## Done when

- HM_PROF shows no turn copies in landscape, and backboardd's GPU time a frame with CC/NC over HDR10 drops by at least
  8 ms against DSP-14's 35-38 ms; host tests pass on A635 and A620.
- DSP-14's fixes still hold (CC slider, CC close, NC corners) and portrait is unchanged; owner confirms.

## Stop and report if

- Any shader refusal, fallback trip (`pa fallback`), GPU fault or backboardd crash with the direct path.
- A CoreAnimation pass that reads its own render target's surface while drawing it (needs a design decision).

## Result log
- 2026-12-08 17:39 DSP-15/mcp [rsv05c (68A93C14)]: Starting DSP-15: created worktree ~/wt/DSP-15 on task/DSP-15; auditing turned-texture path (plugin.py, render.cpp, compiler.cpp) and designing direct rotated rasterization.
- 2026-12-08 18:26 DSP-15/mcp [rsv05c (68A93C14)]: Implemented direct rotated rasterization in core + plugin (HM_ROT_DIRECT=1 default, 0 falls back to turn copies) and committed f47f0343 on task/DSP-15. Host MESA=1 suite passed: 428/428 A635 + 428/428 A620, 0 failures. Building hmetal-mesa task/DSP-15 next.
- 2026-12-08 18:57 DSP-15/mcp [rsv05c (68A93C14)]: Built task_DSP-15-e73dfc6f8f cleanly (HakiosMetal.bundle 9.3 MB, 428/428 core, 17/17 transport, 220/220 e2e). Added HM_PROF>=2 hm_pf_done UAF fix via hakios_metal_cb_defer_thread (f3adb45d, A620 428/428 ok) and started hmetal-mesa rebuild on task/DSP-15.
- 2026-12-08 20:05 DSP-15/mcp [rsv05c (68A93C14)]: Merged task/DSP-15 (f47f0343..589fdf45) into main as 17790fd3. Live overlay task_DSP-15-589fdf4578 (a620 429/429 core, 17/17 transport, 220/220 e2e) verified by owner in landscape Notes rotation (0 scissor refusals, transposed color1 699x1125->1125x699, correct orientation & touch). Remaining: HM_PROF=2 landscape HDR10+CC/NC session (-8ms target, 0 turn copies), A635 host test pass, visual check of DSP-14 CC/NC fixes, state/redfin.toml promotion + overlay drop.
- 2026-12-08 20:55 DSP-15/mcp [rsv05c (68A93C14)]: Promoted HakiosMetal.bundle (task_DSP-15-589fdf4578, sha cbf5090b, main 150f0fd8) into state/redfin.toml, dropped DSP-15 overlay (env restored: HM_UBWC_DISPLAY=1, HM_PROF off), and atomically installed onto phone (backboardd 4077). Host A635 (428/428+17/17+220/220) and A620 (429/429+17/17+220/220) both pass with 0 failures. state diff: 0 drift on HakiosMetal.bundle files and /var/local/hmetal/env (13 pre-existing unrelated drift items: boot rsv05c vs rmed05b, launchd.plist/sapd/uiprobe, fairplay.bin, pre-existing HakiosMetal.dSYM). Remaining before --state done: owner-verified HM_PROF=2 HDR10+CC/NC -8ms target + DSP-14 CC/NC visual check.
- 2026-12-08 21:55 DSP-15/local [rsv05c (68A93C14)]: Closed out per owner: task/DSP-15 merged into main (17790fd3), HakiosMetal.bundle promoted in state/redfin.toml (150f0fd8), overlay dropped, A635+A620 host suites green. Note: HM_PROF=2 HDR10+CC/NC -8ms benchmark & DSP-14 CC/NC visual check left for ad-hoc verification; HM_ROT_DIRECT=0 fallback kept for rollback.
