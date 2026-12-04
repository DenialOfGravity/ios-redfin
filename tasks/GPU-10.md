# GPU-10: HakiosMetal & Adreno 620 enhancements: completion QoS, GMEM binning, upstream backports, screen-off OPP

| | |
|---|---|
| State | todo |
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
