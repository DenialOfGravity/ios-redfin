# GPU-10: HakiosMetal & Adreno 620 enhancements: completion QoS, GMEM binning, upstream backports, screen-off OPP

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/GPU-10` (worktree `~/wt/GPU-10`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 / 2/5 |
| Phone use | medium (mosaic gate, tprobe, hmbench, fpsbench v4 A/B) |
| Owner needed | no |
| Depends on | GPU-09 (done, `b3afd308`: `ir3sweep`, `mosaic.sh`, `tprobe`/`tsample`, `docs/redfin/gpu-perf-guide.md`) |
| Related | GPU-01, GPU-03, GPU-05, GPU-06, GPU-09, PWR-03 |
| Kernel changes | optional (Part 4 only: `xnu/src/bsd/dev/sweet_a6xx.c` for screen-off min GPU OPP) |

## Tooling to use first (added in GPU-09)

Read [docs/redfin/gpu-perf-guide.md](../docs/redfin/gpu-perf-guide.md) before starting. Use the fast iteration ladder
instead of jumping straight to `abshots.sh` or `fpsbench`:

1. **Zero-phone shader check (WSL, ~0.4 s):** `tools/agent/prof/ir3sweep.sh --tsv /mnt/d/ClaudeProjects/iOS_Pixel5/research/ca-metallib/default.metallib` + `ir3sweep-diff.py` before/after any AIR/NIR/ir3 compiler change.
2. **2-second pixel regression gate (phone, 0 `backboardd` restarts):** `tools/agent/prof/mosaic.sh "HM_..."` (16 cells, 64-bit FNV-1a checksums).
3. **Thread QoS / CPU profiling (phone):** `tprobe -t backboardd` and `tsample backboardd 200 4000 | tools/agent/prof/tsample-top.py` (sources in `phone/tools/tprobe.c`, `tsample.c`; built by `phone/tools/build.sh`).
4. **HW counters & texture matrix:** `tools/agent/prof/perfrun.sh`, `tools/agent/prof/texmatrix.sh`.
5. **Final gate:** `pa fpsbench` v4 + `pa benchsum BASE NEW` (3+ runs each).

## Scope (native HakiosMetal + Adreno 620 only; ignore Vulkan/SweetMetal2 fallback)

1. **Part 1 — Completion waiter thread at `QOS_CLASS_USER_INTERACTIVE` (highest ROI, tiny change):**
   - Upstream: `oosexgang/hakios-xnu-kernel` commit `529d602e` (2026-12-03).
   - Live `tprobe -t backboardd` on `rstr07c` (GPU-09, 2026-12-04) confirmed `com.apple.coreanimation.render-server` and
     `hakios.metal.defer` run at policy 2 / prio 55 while unnamed worker threads (including `CommandQueue`'s `std::thread`
     fence waiter) sit at policy 1 / prio 20–31.
   - Upstream measured Control Center open 47.9 -> 57.7 fps, close 47.2 -> 50.3 fps, 150–350 ms completion stalls 20 -> 0.
   - Verify with `tprobe -t backboardd` (confirm waiter thread priority/QoS raised) + `pa fpsbench` v4 A/B.

2. **Part 2 — Re-evaluate `HM_GMEM_BINNING=1` on Adreno 620:**
   - Motivation: Pixel 4a (Adreno 618, `lopro104/hakios_device_google_sunfish` `3b808872`, 2026-12-02) enabled
     `metal_gmem_binning=1`, cutting a 56-tile / 74-draw pass from 14.0 -> 8.5 ms (buffer GPU time 21.9 -> 15.7 ms).
   - `redfin` already has `HM_GMEM_BINNING` (`GPU-01` `a4e84281`, off by default), and `mosaic.sh "HM_GMEM_BINNING=1"`
     passed 16/16 exact pixel match on `rstr07c` (GPU-09).
   - A/B benchmark with `perfrun.sh`, `abshots.sh`, and `pa fpsbench` v4; promote default on if it wins cleanly with
     zero visual artefacts.

3. **Part 3 — Upstream `hakios-xnu-kernel` Nov 18–30 `components/metal/` backports into `phone/hmetal/upstream/`:**
   - Widget GPU rendering + static-group group-0 collision fix: `0cd34060`, `044aa095`, `a84c96de`.
   - Crash/UAF/fuzz hardening: `e6585602` (AIR bitcode reader bounds — 135 fuzzed crashes/hangs), `d7170b7f` (queue
     lifetime, per-user stage cache perms, deferred refusal ordering), `b38d5c99` (deferred CB job-counter UAF),
     `5b813eab` (surface-wrap double-close race), `46dae65a` (queue freed in last completion).
   - Correctness/app compatibility: `984e334e` (multi-slice/depth-layer passes, >2^20 word indirect splits), `22e6af71`
     (texture reads regardless of usage, single-plane IOSurface views), `80dfcc2e` (AIR resource indices from function
     constants).
   - Validate compiler changes first with `ir3sweep.sh` + `ir3sweep-diff.py`, then `mosaic.sh`, then `pa fallback` /
     `pa fpsbench`.

4. **Part 4 — Screen-off minimum GPU OPP lock (`xnu/src/bsd/dev/sweet_a6xx.c`):**
   - Motivation: `qiumochen/UniXNU-zizhan` `17ccd80` pinned the GPU to its lowest clock while display is off, preventing
     spurious background wakes from boosting GPU clocks (457 -> 422 mA standby on zizhan).
   - Optional follow-up: purgeable Metal memory discard (`MTLPurgeableStateEmpty`, ref `Droid-VM/NativeMetal` `86fd95c` /
     `46fdc91`).

## Done when

- Parts 1–3 (and Part 4 if kernel change is included) verified with `ir3sweep-diff.py`, `mosaic.sh` (16/16 PASS),
  `tprobe -t backboardd`, and `pa fpsbench` v4 (`pa benchsum` showing no regressions and expected improvements),
  plus 10-min smoke test and merge into `main`.

## Results (2026-12-04)

- **Part 1 — Completion waiter QoS (upstream `529d602e`, `phone/hmetal/upstream/src/command.cpp`):**
  - `CommandQueue::waiter` sets thread name `hakios.metal.waiter` and `QOS_CLASS_USER_INTERACTIVE` via `pthread_set_qos_class_self_np` on Darwin.
  - Verified live with `tprobe -t backboardd` on `rkmv01d` and `rgpu10a`: `hakios.metal.waiter` moved from unnamed policy 1 prio 20–31 to policy 1 prio 37.
  - Post-respring 3x `pa fpsbench` v4 A/B on `rkmv01d` (`pa benchsum gpu10-base gpu10-p1p3`, same post-respring state, 0 dropped, `metal: all on hm`):
    - `cc`: on-time **81.3% → 83.6%** (+2.3 pts), `v2` 328 → 274, `p99` 88.9 → 77.8 ms.
    - `settings`: on-time **98.1% → 98.8%**, `lost/s` **26.8 → 14.8 ms/s** (-45%), stalls 3 → 0, `thread` hitches 6 → 0, `worst_ms` 88.9 → 55.6 ms.
    - `close` / `close2`: hitches **1/2 → 0/0**, `worst_ms` 33.3 → 22.2 ms.
    - `open`: stalls **1 → 0**, `worst_ms` 77.8 → 33.3 ms, `gpu p50` 5.3 → 5.0 ms.
    - `pages`: within noise (84.8% vs 83.8%; `client` hitches 170 → 143, `render` 6 → 3).
  - Cold-boot smoke on `rgpu10a` (`rgpu10a-smoke`, signal bars): `cc` **84.0%** on-time (vs `gpu06-smoke` 76.6%), `open` **88.9%** (vs 64.6%), `open2` **61.1%** (vs 40.4%), `close`/`close2` 0 hitches, `settings` 97.7%.

- **Part 2 — Re-evaluation of `HM_GMEM_BINNING=1` on Adreno 620:**
  - Confirmed `HakiosMetalCA.orig.m:5146` already enables hardware binning (`hakios_metal_cb_set_gmem_binning(_cb, (hm_gmem_off() & 16) == 0)`) on every GMEM pass; the redundant `HM_GMEM_BINNING` env switch from `a4e84281` was removed in `754e7a2e`.
  - Adreno 620 `perfrun.sh` (60 frames, `RBBM:0,SP:0,SP:1,TP:0,UCHE:0`): binned GMEM (`HM_GMEM=2`) speeds up textured linear passes (`W10` aon 1.09 → 0.98 s / -10.1%, `W12` 1.29 → 1.00 s / -22.5%, `UCHE` -44%, `TP` -38%), while untextured fills (`W5`/`W8`) are 6.8–18.9% faster in sysmem.
  - Tested lifting `backboardd`'s GMEM autotuner cap from `HM_GMEM=auto` (8 tiles) to `HM_GMEM=auto,64` (`gpu10-p1p3` vs `gpu10-gmem64`, 3 runs each): regressed `cc` (83.6% → 81.2%, `p99` 77.8 → 88.9 ms), `open` (84.7% → 80.6%), `pages` (83.8% → 83.0%), and `settings` (98.8% → 98.1%) because CA's display and memoryless surfaces are already UBWC-compressed in sysmem. Reverted to `HM_GMEM=auto` (`MobileSlideShow:HM_GMEM=auto,128` unchanged).

- **Part 3 — Upstream `hakios-xnu-kernel` Nov 18–30 backports (`phone/hmetal/`):**
  - Audited all 11 commits against `phone/hmetal/`:
    - Already present: `e6585602` (`1a709b45`), `984e334e` (`97f84038` + `413c04a8`), `b38d5c99` (`DeferTally` + detach), `5b813eab` (`HM_SURFACE_HANDOVER`), `d7170b7f` queue lifetime/`QueueHold`/cache `fstat`/`kPitchMax`, `22e6af71` `wrapSurfacePlane` (`c57c9d16`), `a84c96de` `WidgetRenderer_Default` on GPU (all procs on HM via `m2shim.m`) & `waitUntilScheduled` (`_sent` in `ws-hm-defer`).
    - N/A on redfin: `0cd34060`, `044aa095` (upstream GMEM `appendGrouped` static draw-state groups are not in redfin's `render.cpp`; redfin's `HM_PASS_STATIC` is a separate sysmem head-carry path).
    - Backported missing pieces:
      - `80dfcc2e`: AIR resource `air.location_index` computed from function constants (`phone/hmetal/mesa/air/air_private.h`, `air_to_nir.c`).
      - `22e6af71` (part 1): allow sampling/reading textures without `shader-read` usage (`render.cpp`, `compute.cpp`, `render_test.cpp`, `compute_test.cpp`).
      - `d7170b7f` (remaining): `Texture::sourceBytes` + `hakios_metal_buffer_holds_region` bounds checks on CPU buffer→texture copies (`texture.hpp`, `texture.cpp`, `hakios_metal.h`, `c_api.cpp`, `plugin.py`) and deferred refusal ordering in `hakios_metal_cb_draw_indexed` / `hakios_metal_cb_clear`.
      - `46dae65a`: `c_api_a_queue_freed_inside_its_last_buffers_callback` host unit test (`c_api_test.cpp`).
  - Gates:
    - `hmesa` build (`task_GPU-10-1f4283f45b`): 59/59 A635 fixtures identical, 0 refused.
    - `ir3sweep-diff.py` on QuartzCore `default.metallib` (A620): `0 shaders changed (0 status), net instrs +0, net spills +0`.
    - `hmetal-mesa` host tests (`task_GPU-10-eb335bd51f`): `405/405` upstream, `16/16` transport, `216/216` e2e on both A635 and A620 (0 failures).
    - `mosaic.sh`: `16/16` exact 64-bit FNV-1a pixel match vs golden on both `rkmv01d` and `rgpu10a`.

- **Part 4 — Screen-off minimum GPU OPP lock (`xnu/src/bsd/dev/sweet_gpu.c`, after `qiumochen/UniXNU-zizhan` `17ccd80`):**
  - Added `kern.sweet_gpu_off_level` (RW sysctl, default `1` = 275 MHz LOW_SVS; `0` = display-on policy) synced on `sweet_display_off` transitions via `sweet_gpu_bus_pm_tick()` (fixed-level mode) and clamped in `dcvs_thread` / `sweet_gpu_dcvs_boost` (DCVS mode).
  - Verified live on `rgpu10a` (`builds/xnu/task_GPU-10-eb335bd51f`, UUID `E2610C69-160F-31AF-A7E0-8A115E9951A8`, `panic 0`):
    - Display ON → `625 MHz`; `pa sleep` → `275 MHz`; live toggle `kern.sweet_gpu_off_level 1→0→1` while screen off → `625 → 275 MHz`; `kern.sweet_gpu_dcvs 1` while screen off → pinned at `275 MHz` (below `dcvs_floor_mhz=400`); `pa wake` → `625 MHz` restored immediately.

## Result log
- 2026-12-04 20:43 GPU-10/antigravity [rgpu10a (E2610C69)]: merged: e5374ae6 (rgpu10a verified, kern.uuid E2610C69, 10m+ smoke ok, metal: all on hm). Part 1 (529d602e): hakios.metal.waiter at QOS_CLASS_USER_INTERACTIVE (tprobe prio 37); v4 post-respring A/B (gpu10-base vs gpu10-p1p3, 3x each): CC on-time 81.3->83.6% (p99 88.9->77.8 ms), Settings 98.1->98.8% (lost/s 26.8->14.8 ms/s, stalls 3->0, thread hitches 6->0), close hitches 1/2->0/0, open stalls 1->0 (worst 77.8->33.3 ms); cold-boot rgpu10a-smoke CC 84.0%, open 88.9%, settings 97.7%. Part 2: confirmed hardware binning already on by default in HakiosMetalCA.orig.m:5146 (HM_GMEM_BINNING dropped in 754e7a2e); perfrun W10/W12 -10/-22.5% in binned GMEM, but backboardd HM_GMEM=auto,64 regressed CC/open/pages vs auto (kept auto). Part 3: backported missing Nov 18-30 upstream fixes (80dfcc2e computed AIR locations, 22e6af71 shader-read usage, d7170b7f sourceBytes/buffer_holds_region + deferred refusal ordering, 46dae65a queue-in-callback test); ir3sweep-diff 0 shaders changed/0 spills, host suite 405+16+216 PASS on A635 & A620, mosaic.sh 16/16 exact match. Part 4 (zizhan 17ccd80): kern.sweet_gpu_off_level=1 pins A620 to 275 MHz LOW_SVS when display off (both fixed and DCVS modes), restoring 625 MHz on wake.
