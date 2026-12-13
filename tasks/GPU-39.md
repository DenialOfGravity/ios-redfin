# GPU-39: AMP UI scheduler P-cluster binding + P3 3D/compiler/power GPU architecture

| | |
|---|---|
| State | doing |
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
