# GPU-38: GPU stack factorisation, HakiosMetalCA.orig.m commit, and deep dead-code retirement

| | |
|---|---|
| State | done |
| Owner | GPU-38/rorya |
| Branch | `task/GPU-38` (worktree `~/wt/GPU-38`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 (replaces 7,500-line Python-embedded ObjC `plugin.py` patcher with compiler-checked `.m`/`.h` modules, retires dead v1 `SweetMetal` & ~6,500 lines of rejected GPU experiments/legacy Mesa/A618-A640 code, and splits `render.cpp`/`compiler.cpp`/`c_api.cpp`/`texture.cpp`/`a6xx.hpp`/`air_to_nir.c`/`sweet_gpu.c` monoliths) / 4/5 |
| Phone use | medium (`mosaic.sh` 16/16 + 8/8 UBWC, `HM_UBWC_DISPLAY=0` visual checks, verified RAM-boot + 10-min smoke for kernel v1 retirement & `sweet_gpu.c` split) |
| Owner needed | no (owner approved committing `HakiosMetalCA.orig.m` and retiring dead v1 `SweetMetal` on 2026-12-13) |
| Depends on | `GPU-37`, `GPU-39` Part 1 (scheduler quick win) |
| Related | `GPU-36`, `GPU-37`, `GPU-39` |
| Learnings | `gpu`, `hmetal`, `gmem`, `metal`, `cull`, `fpsbench`, `iosurface` |
| Visual check | yes — `HM_UBWC_DISPLAY=0` sanity shots on Home and Control Center (verified first by `mosaic.sh`) |
| Kernel changes | yes — retire dead v1 `SweetMetal` (`sweetmtl=1`) from `SweetAccelerator.cpp` / `sweet_gpu.c`, prune dead A618/A640 `#if A6_GPU_ID` branches, and split `sweet_gpu.c` cleanly |

## Goal

Factorise the monolithic GPU codebase (`plugin.py`, `render.cpp`, `compiler.cpp`, `c_api.cpp`, `texture.cpp`, `a6xx.hpp`, `air_to_nir.c`, `sweet_gpu.c`), commit `HakiosMetalCA.orig.m` directly into git, retire dead v1 `SweetMetal` (`sweetmtl=1`, preserving `sweetmtl=2` / `SweetMetal2` Turnip fallback), and delete remaining rejected GPU experiments with zero functional or performance regression.

## Checkpoints

## Result log
- 2026-12-14 00:31 GPU-38/rorya [rtr-0067 (DEB53EE5)]: starting GPU-38 (HakiosMetalCA.orig.m commit + plugin.py modularisation + deep dead-code pruning + monolith splits + v1 SweetMetal retirement); read learnings: gpu, hmetal, gmem, metal, cull, fpsbench, iosurface.
- 2026-12-14 01:10 GPU-38/rorya [rtr-0067 (DEB53EE5)]: Built GPU-38 userspace (hmetal-mesa 44fe8e60, 442+18+228 tests ok, -Wall -Werror plugin) and XNU kernel (a2e5cb01, retired sweetmtl=1 + A6_GPU_ID + split sweet_gpu.c); booting RAM train
- 2026-12-14 01:22 GPU-38/rorya [rtr-0068 (D6BCD92C)]: merged: task/GPU-38 (dcfa898c) into main (f4ea6567), not pushed. Verified rtr-0068 (11+ min smoke, 0 GPU faults), 442/442 Mesa + 18/18 transport + 228/228 e2e, mosaic 16/16 + 8/8 UBWC exact, HM_UBWC_DISPLAY=0 Home/CC shots clean, fpsbench parity (pages 84.4%, settings 98.5% 1 hitch 0 stalls, cc 84.8%).
