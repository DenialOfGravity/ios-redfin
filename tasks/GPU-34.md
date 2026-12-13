# GPU-34: Post-GPU-31/32/33 follow-ups: deferEncode/draw CPU hotspots, pages/open2/cc stutter, warm-cache HM_SPEC_ASYNC, and tooling fixes

| | |
|---|---|
| State | done |
| Owner | local |
| Branch | `task/GPU-34` (worktree `~/wt/GPU-34`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (targets the remaining 4.36 ms/frame defer CPU, `pages`/`open2`/`cc` hitches, safe default-on async pipeline compilation, and three tooling/profiler bugs) / 3/5 (independent parts: Part D quick fixes 1/5, Part C 2/5, Part A 3/5, Part B 3-4/5) |
| Phone use | medium (`mosaic.sh`, `HM_PROF=1`/`HM_TRACE=1` short traces, `fpsbench` interleaved A/Bs, cold-cache `HM_SPEC_ASYNC` check) |
| Owner needed | no |
| Depends on | nothing (builds on merged `GPU-31` `6bfc2cdc`, `GPU-32` `a54f707a`, `GPU-33` `ff0c7663`) |
| Related | GPU-31, GPU-32, GPU-33, GPU-30, GPU-28, GPU-29 |
| Learnings | `gpu`, `hmetal`, `fpsbench`, `gmem`, `cull` |
| Visual check | yes (for Part C warm-cache `HM_SPEC_ASYNC` and any render/cull changes in Parts A/B: `HM_UBWC_DISPLAY=0` screenshots on Home/CC/Settings) |
| Kernel changes | none expected (userspace `phone/hmetal/`, `tools/agent/`; escalate if Part B finds a kernel scheduling cause) |

## Problem

Live `HM_PROF=1`, `HM_TRACE=1`, and interleaved `fpsbench` profiling on `rtr-0062` while closing `GPU-31` Part 3 (`2fbf04c0`), `GPU-32` (`b2a3e72a`), and `GPU-33` (`cd788eb0`) exposed four concrete areas of remaining headroom and bugs:

### Part A — Remaining `backboardd` defer/encode/finish CPU hotspots (~5.3 ms/buffer on CC)

Live `HM_PROF=1` on `backboardd` after `GPU-31` Pass 3 (`builds/hmetal-mesa/task_GPU-31-2fbf04c09f`, Control Center 300-buffer averages, ~213 draws / 9.0 passes per buffer) pinpoints where CPU time still goes:
- `deferDraw`: **`4,345–4,365 us/buffer` (`20.4 us/draw`)**, breaking down into:
  - `deferEncode` (`render::encodeInPass` in `phone/hmetal/upstream/src/render.cpp`): **`1,953–1,975 us/buffer` (`9.2 us/draw`, 45%)** — descriptor assembly, pushed-constant copy/packing, and PM4 stream emission.
  - Unaccounted `CommandBuffer::draw` middle (`cullFindDraws`, `staticKey` build/compare, dedup setup): **`~720 us/buffer` (`3.4 us/draw`)**.
  - `drawCullNote` (`cullNote()` in `render.cpp`): **`485–504 us/buffer` (`2.3 us/draw`)** — runs on every draw even when culling cannot fire or is disabled for the pass.
  - `drawCommon` (`phone/hmetal/upstream/src/c_api.cpp` binding marshalling): **`445 us/buffer` (`2.1 us/draw`)**.
  - `drawPrologue` (`380 us/buffer`, `1.8 us/draw`) + `drawPassOpen` (`310–329 us/buffer`, `35–37 us/pass`).
- `finish` (waiter thread CB teardown): **`580–729 us/buffer`**.
- `deferRelease` (post-commit `DrawPost` teardown): **`235–248 us/buffer`**.
- `submit` is already down to `254–287 us/buffer` (`gpuSubmit 161–191 us`, `ioSubmit 78–106 us`).

### Part B — Remaining `fpsbench` stutter in `pages`, `open2`, and `cc`

Pooled 2x interleaved `fpsbench` on current `main` (`gpu31-p3-opt`, `2fbf04c09f`) shows three distinct remaining hitch sources:
1. **`pages` (`82.8%` on-time, `11.6` hitches/100 frames, `lost/s 284.5`):** `gpu>vs` is only **`3.6%`** (`gpu p50 3.9 ms`, `p95 9.4 ms`), while **`143` of `222` hitches are `thread` and `79` are `client`** (`ring 0`, `render 0`). This is SpringBoard/CA thread scheduling or commit pacing rather than GPU fill.
2. **`open2` (`51.5%–62.6%` on-time, `lost/s 283–364`):** **`82.5%–87.9%` `gpu>vs`** (`gpu p50 13.1 ms`, `p95 18.1–19.9 ms`, `max 21.4–25.2 ms`) — pure GPU fill/bandwidth during the Settings re-open zoom blur animation.
3. **`cc` (`82.9%` on-time, `2.7` hitches/100, `16` stalls, `p99 72.2 ms`):** still **`20.3%` `gpu>vs`** (`gpu p95 17.2 ms`, `max 28.1 ms`), driven by full-screen `1125x2436` sysmem passes (`gpu.md` L27/L28/L31), plus `21` `thread` and `13` `client` hitches.

### Part C — Warm-cache fast path for `HM_SPEC_ASYNC=1`

`GPU-32` fixed `HM_SPEC_ASYNC=1` (`hmetal.md` L6: cold-cache encode freezes >100 ms dropped from `6` (`max 331.3 ms`) to `0` (`max 47.9 ms`), `32/32` async compiles completed), but kept `HM_SPEC_ASYNC=0` opt-in for `backboardd` because `hakiosProgramFor:` currently dispatches asynchronously **before** checking the on-disk specialization cache. Checking the disk cache synchronously first (~1–2 ms on warm hits) and only dispatching asynchronously on a true cold compiler miss would eliminate cold-cache freezes **without** dropping frame-1 draws on warm-cached static layers, allowing `HM_SPEC_ASYNC=1` to be evaluated for default-on.

### Part D — Tooling, benchmark, and profiler bugs discovered

1. **Pre-existing `hmbench.m:742-746` OOB debug pixel read (`gpu.md` L32):** `hmbench.m` samples hardcoded debug pixel coordinates `pts[8][2]` up to `(1000, 2300)` even when `mosaic.sh` runs `--size 360x640` (`983 KB` surface), reading ~3.5 MB past the IOSurface and intermittently segfaulting (`SIGSEGV` under ASLR, observed on `W8`/`W9`/`W11`/`W12`).
2. **`pa state revert` + `tools/agent/phonelog.py:106` `PermissionError`:** running `pa state revert /var/local/hmetal/env:KEY` reverts the phone key cleanly, then fails when journaling with `PermissionError: [Errno 13] Permission denied: '/var/local/hmetal'` (looks like `JOURNAL` or a path arg is mis-resolved).
3. **`HM_PROF>=2` + `HM_DEFER=1` UAF crash (`hmetal.md` L3):** `hm_pf_done` in `phone/hmetal/bench/plugin.py` keeps a raw `hakios_metal_queue*` (`dqueue`) and calls `hakios_metal_queue_defer_thread` on it every pace window; once CoreAnimation releases that queue, `Deferrer::describe` locks a destroyed `std::mutex` → `SIGABRT` on `hakios.metal.waiter`.

## Goal

1. **Part D (quick wins, land first or standalone):** Fix `hmbench.m:742` OOB pixel sampling so `mosaic.sh` is 100% deterministic at `360x640`; fix `phonelog.py` `PermissionError` on `pa state revert`; fix `hm_pf_done` queue UAF under `HM_PROF>=2` + `HM_DEFER=1`.
2. **Part C:** Add a synchronous disk-cache lookup before async dispatch in `HM_SPEC_ASYNC=1`, verify both cold-cache (0 >100 ms freezes) and warm-cache (0 frame-1 dropped static layers, visual check with `HM_UBWC_DISPLAY=0`), and evaluate promoting `HM_SPEC_ASYNC=1` as default.
3. **Part A:** Profile inside `render::encodeInPass`, `CommandBuffer::draw` middle, `cullNote`, and `CommandBuffer::finish` via host bench + live `HM_PROF=1`, and cut remaining per-draw / per-buffer CPU (`dq` and `finish`) without regressing host/e2e/mosaic tests.
4. **Part B:** Diagnose the `pages` `thread`/`client` hitches (using `sweettrace` / `frame-causes.py`) and the `open2` / `cc` `gpu>vs` passes (using `HM_PERF=0xf` / `hm-passes`), then implement and A/B-verify the highest-ROI win (or split any kernel-side scheduler finding into a dedicated task).

## Steps

1. **Part D — Tooling & profiler fixes:**
   - Clamp/scale `pts[8][2]` in `phone/hmetal/bench/hmbench.m:742` to `[0, W-1] x [0, H-1]` (or skip out-of-bounds sample points without changing the FNV-1a checksum `h`), rebuild `hmbench`, and run `mosaic.sh` 5x at default `360x640` to confirm 0 crashes and 16/16 exact.
   - Trace and fix `tools/agent/phonelog.py:106` `PermissionError` during `pa state revert /var/local/hmetal/env:KEY`.
   - Fix `hm_pf_done` raw `dqueue` UAF in `phone/hmetal/bench/plugin.py` (cache the defer-thread string or hold a ref / clear on queue destroy) and verify brief `HM_PROF=2` + `HM_DEFER=1` stability.
2. **Part C — Warm-cache fast path for `HM_SPEC_ASYNC=1`:**
   - Inspect `hakiosProgramFor:` in `phone/hmetal/bench/plugin.py` and probe the on-disk specialization cache synchronously before falling into `dispatch_async` on cold miss.
   - Verify with both warm-cache and isolated cold-cache A/Bs, `HM_UBWC_DISPLAY=0` visual screenshots (Home, CC, long-press, Spotlight), and `mosaic.sh 16/16`.
3. **Part A — `deferEncode` / `CommandBuffer::draw` / `finish` CPU pass:**
   - Add targeted host microbench / temporary sub-timers inside `render::encodeInPass`, `cullNote`, `staticKey`/dedup, and `CommandBuffer::finish`.
   - Optimize top verified hotspots (e.g., skip `cullNote` when culling is inactive/ineligible, streamline `encodeInPass` constant/descriptor/PM4 emission, reduce `finish` refcount/cleanup churn), verifying `444/444` upstream host + `18/18` transport + `226/226` e2e (`CHIP=a620`) and `mosaic.sh 16/16`.
4. **Part B — `pages` / `open2` / `cc` stutter investigation & fix:**
   - Capture short `sweettrace` + `HM_TRACE=1` on `pages` swipes and `open2` (Settings re-open) to identify what causes `pages` `thread`/`client` hitches (143/79) and which exact passes push `open2` to `13.1 ms` p50 / `82.5% gpu>vs`.
   - Implement the highest-ROI fix (or document/split if root cause is outside `hmetal` userspace).
5. **Final verification & promotion:**
   - Interleaved `fpsbench` A/B (`HM_UBWC_DISPLAY=1`, `HM_TRACE=0`, `HM_PROF` unset) vs pre-GPU-34 `main`.
   - Update `state/redfin.toml` if `HakiosMetal.bundle` / env defaults change, merge locally into `main` (never push), drop overlay, verify `pa state diff --against-main` clean on managed GPU paths, record learnings, and checkpoint `done`.

## Done when

- Part D: `hmbench` passes 5x consecutive `mosaic.sh` runs at `360x640` with 0 crashes; `pa state revert` exits cleanly without `phonelog.py` `PermissionError`; `HM_PROF=2` + `HM_DEFER=1` does not abort on queue release.
- Part C: `HM_SPEC_ASYNC=1` hits disk cache synchronously on warm shaders (0 dropped frame-1 static draws) and compiles asynchronously on cold misses (0 >100 ms freezes), with clear promotion decision recorded.
- Part A & B: Measurable `dq`/`finish` CPU reduction and/or `fpsbench` pacing improvement (`pages` hitches, `open2` `gpu>vs`, or `cc` on-time/hitches) verified via interleaved A/B, `444/444`+`18/18`+`226/226` A620 tests, and `mosaic.sh 16/16` exact.
- All changes committed and merged locally into `main` with clean phone hygiene (no active overlays or debug env overrides).

## Stop and report if

- Part B traces show `pages` `thread`/`client` hitches are caused by kernel thread scheduling (`xnu/src`) rather than `hmetal` — split into a kernel task rather than mixing kernel changes into a pure-userspace GPU task.
- Any optimization regresses `mosaic.sh` pixel checksums, causes visual artifacts under `HM_UBWC_DISPLAY=0`, or introduces `HM_SPEC_ASYNC` missing layers on warm cache.

## Result log

- 2026-12-13 (created from GPU-31/32/33 closeout discoveries; see `docs/learnings/gpu.md` L31-L32, `docs/learnings/hmetal.md` L6, and `pa benchsum gpu31-p3-base gpu31-p3-opt`).
- 2026-12-13 12:25 local [rtr-0062 (FEDA2604)]: Started GPU-34 (worktree ~/wt/GPU-34 on task/GPU-34). Learnings read: gpu (L21-L32), hmetal (L1-L6), fpsbench (L1-L2), gmem (L1-L4), cull (L1). Proceeding with Part D tooling/profiler fixes first.
- 2026-12-13 13:19 GPU-34/antigravity [rtr-0062 (FEDA2604)]: Merged task/GPU-34 locally into main (not pushed). All 4 parts complete: Part D fixed hmbench.m:742 OOB sample (5x mosaic 360x640 16/16 exact, 0 crashes), pa/pf-env.sh/mosaic.sh PF/P env clobber, and verified DSP-15 HM_PROF=2+HM_DEFER=1 stability; Part C added warm-cache hakios_metal_program_specialize_cached (25/25 warm hits in 0.88-1.22ms, 0 drops, clean visual shots) and promoted backboardd:HM_SPEC_ASYNC=1; Part A landed Texture desc cache, lock-free ProgramMemo, inline PushedRange, O(1) vertexFormatInfo LUT, live DirectDedup cull offsets, caGeometry cleanup, hasArgbufs skip, and finishRecycle/Handlers sub-timers (CC ks p50 -5.3%, Pages dq mean -6.5% ks -12.4%); Part B characterized pages/cc post-lift settle disp_w>3 hitches (84/101 pages, 8/14 cc) and open2 A620 fill saturation (3x 1125x2436 = 10.12/12.21ms @ 192-196% SP). Promoted HakiosMetal.bundle 961db68f0d + backboardd:HM_SPEC_ASYNC=1 (444+18+226 a620 tests, mosaic 16/16, 2x ABBA fpsbench cc 83.9->84.9% stalls 35->29 lost/s 240.3->223.4, pages 84.8->85.4% thread 81->66, close2 93.5->97.1%, fps all 36.8->37.35). Phone matches main on managed GPU paths, overlay dropped.
