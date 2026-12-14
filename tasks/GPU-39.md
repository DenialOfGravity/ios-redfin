# GPU-39: AMP UI scheduler P-cluster binding + P3 3D/compiler/power GPU architecture

| | |
|---|---|
| State | done |
| Owner | GPU-39/rorya |
| Branch | `task/GPU-39` (worktree `~/wt/GPU-39`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 (Part 1: eliminates remaining `pages`/`open2`/`cc` A55 E-core spill on CA display, render-server, and foreground app-main threads via native AMP Edge cluster binding; Part 2: 3D LRZ + depth/MSAA GMEM, HW clock gating `RBBM_CLOCK_CNTL*` + `CP_PROTECT` + GMU IFPC / screen-off RPMh, `air_to_nir.c` unconditional SSA + double-compile fix, `CP_SET_DRAW_STATE` pre-baked groups) / 4/5 |
| Phone use | heavy (verified RAM-boot, `pa trace` E/P residency checks, `ABBA` `fpsbench`, `mosaic.sh`, `HM_UBWC_DISPLAY=0` visual checks, power/idle verification, 10-min smoke test) |
| Owner needed | no |
| Depends on | `GPU-37` (Part 1 first; Part 2 after `GPU-38`) |
| Related | `GPU-36`, `GPU-37`, `GPU-38` |
| Learnings | `gpu`, `hmetal`, `gmem`, `metal`, `cull`, `fpsbench`, `iosurface` |
| Visual check | yes — `HM_UBWC_DISPLAY=0` sanity shots after Part 2 3D/LRZ/GMEM changes |
| Kernel changes | yes — Part 1: `kern.sweet_ui_pbind` in `sched_prim.c`/`sweet_gpu.c`; Part 2: `RBBM_CLOCK_CNTL*`, `CP_PROTECT`, GMU IFPC, `sweet_rpmh_sw` |

## Goal

- **Part 1 (before `GPU-38`):** Add `kern.sweet_ui_pbind` bitmask in `sched_prim.c` + `sweet_gpu.c` for native AMP Edge P-cluster binding of `com.apple.coreanimation.display`, `com.apple.coreanimation.render-server`, and `SpringBoard`/foreground app-main threads; A/B test hard vs soft binding on `pages`, `open2`, and `cc`; promote proven winner and merge locally.
- **Part 2 (after `GPU-38`):** Implement P3 3D/compiler/power improvements (`LRZ` + depth/MSAA GMEM, `air_to_nir.c` unconditional `nir_lower_vars_to_ssa` + `compileStageFresh` double-compile fix, `CP_SET_DRAW_STATE` pre-baked groups, `RBBM_CLOCK_CNTL*` HW clock gating + `CP_PROTECT` + GMU IFPC / screen-off RPMh), verify and merge locally.

## Checkpoints

## Result log
- 2026-12-13 23:57 GPU-39/rorya [rtr-0065 (A42A18BD)]: starting GPU-39 Part 1 (AMP Edge P-cluster binding for CA display/render-server/app-main via kern.sweet_ui_pbind); read learnings: gpu, hmetal, gmem, metal, cull, fpsbench, iosurface.
- 2026-12-14 00:30 GPU-39/rorya [rtr-0067 (DEB53EE5)]: Part 1 merged into main (task/GPU-39@2d485779, verified rtr-0067, 10-min smoke clean): kern.sweet_ui_pbind=15 soft-binds display+render-server+appmain to P-cluster (-13.7% UI CPU time, 0.0% A55 spill; ABBA fpsbench pages 82.1->83.3% hitches 14.2->12.6/100, open 86.4->89.5%, settings hitches 6->2 0 stalls 34.2->36.8 fps, cc stalls 33->26). Pausing GPU-39 for GPU-38 factorisation before Part 2.
- 2026-12-14 01:23 GPU-39/rorya [rtr-0068 (D6BCD92C)]: Resuming GPU-39 Part 2 on top of merged GPU-38 (main f4ea6567): compiler (air_to_nir SSA + split + compileStageFresh single-translate retry), 3D/pipeline (LRZ + depth/MSAA GMEM + CP_SET_DRAW_STATE), and kernel HW/power (RBBM_CLOCK_CNTL* HWCG + CP_PROTECT + GMU IFPC / screen-off RPMh evaluation); read learnings: gpu, hmetal, gmem, metal, cull, fpsbench, iosurface.
- 2026-12-14 01:42 GPU-39/rorya [rtr-0068 (D6BCD92C)]: Built GPU-39 Part 2 XNU (bca78413aa, a620_hwcg + a650_protect, result ok) and hmesa (af040115, 59/59 fixtures); booting GPU-39 RAM train while hmetal-mesa builds (recoverable via fastboot -> rtr-0068 if HWCG/CP_PROTECT misbehaves).
- 2026-12-14 01:45 GPU-39/rorya [rtr-0069 (7C0977B9)]: Testing kern.sweet_rpmh_sw=2 (screen-off MC0/SH0 DDR/MemNoC drop) across sleep->wake cycle on rtr-0069; auto-reverts to 0 on exit.
- 2026-12-14 01:59 GPU-39/rorya [rtr-0069 (7C0977B9)]: merged: task/GPU-39 (302d656a) into main (25c92116), not pushed. Part 1 (d136b23f, rtr-0067) + Part 2 (bca78413/302d656a, rtr-0069 verified 16+ min smoke, 0 GPU/CP_PROTECT faults): unconditional air_to_nir SSA + single-translate preamble spill retry (hmesa af04011597, 59/59 gen-fixtures); A620 HM_LRZ=1, HM_GMEM_DEPTH=1 + bounds, HM_DRAW_STATE=1 CP_SET_DRAW_STATE groups, barrierLight depth/stencil/LRZ_FLUSH skips (hmetal-mesa bca78413aa, 443+18+222 tests, mosaic 16/16+16/16 GMEM+8/8 UBWC exact, HM_UBWC_DISPLAY=0 shots clean, warm fpsbench bbd 29.5% open 92.5% close 98.6% settings 98.9% gpu p95 1.9ms close2 99.3% pages 82.4% cc 82.5% 0 ring lost); kernel a620_hwcg + a650_protect CP_PROTECT_CNTL=0xb defaults + live sysctls, kern.sweet_rpmh_sw=2 sleep/wake clean, GMU IFPC deferred pending OOB GPU_SET bracketing.
