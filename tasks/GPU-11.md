# GPU-11: HakiosMetal Maps and Safari re-evaluation, global switches, purgeable memory, waiter QoS, upstream backports, and GPU DCVS

| | |
|---|---|
| State | done |
| Owner | antigravity |
| Branch | `task/GPU-11` (worktree `~/wt/GPU-11`) |
| Priority | P1 |
| Value / complexity | 4/5 / 3/5 |
| Phone use | heavy |
| Owner needed | no |
| Depends on | GPU-10 |
| Related | GPU-01, GPU-03, GPU-05, GPU-06, GPU-10 |
| Kernel changes | none (evaluated `kern.sweet_gpu_dcvs=1` live on `rgpu10a`; kept default `0`) |

## Problem

1. **Maps and Safari under-tuned on native HakiosMetal**: Both apps run on native HakiosMetal (`metal: all on hm`), not SweetMetal2 fallback, yet `state/redfin.toml` left key performance switches (`HM_CULL=2`, `HM_DEADFILL=2`, `HM_PLUG_FAST=1`, `HM_DRAW_SKIP=all`, `HM_NOUC=1`, `HM_XR_REUSE=1`, `HM_GMEM=auto`, `HM_MEMLESS=1`, `HM_UBWC_MEMLESS=1`) scoped to `backboardd` only. Additionally, `com.apple.WebKit.GPU:HM_CA_B3A8=0` was documented in `state/redfin.toml` comments but omitted from the config, leaving `*:HM_CA_B3A8=1` active in Safari/WebKit. Maps ran with `HM_RT_CACHE=24` while allocating a 42.2 MB (`44277760` B) MSAA render target every frame — thrashing the kernel GPU pool at ~1.5 GB/s until hitting `ENOMEM` (`gave no buffer`, 141 refused textures/copies).
2. **Stubbed purgeable Metal memory**: `HakiosMetalBuffer` and `HakiosMetalTexture` lacked real `MTLPurgeableStateVolatile`/`Empty` backing discard and OS memory-pressure purging (`DISPATCH_SOURCE_TYPE_MEMORYPRESSURE`).
3. **Waiter thread scheduling gap**: GPU-10 lifted `hakios.metal.waiter` to `QOS_CLASS_USER_INTERACTIVE` (policy 1 / prio 37), still below `backboardd`'s `com.apple.coreanimation.display.primary` and `hakios.metal.defer` (policy 2 / prio 54) and below `Maps`'s UI/render threads (prio 47).
4. **Remaining upstream `hakios-xnu-kernel` commits**: `09c12530` (immortal `gFeMemo*` to prevent exit-time static-destructor UAF) and `9fb61a08` (zero ATX watermark `{0, 0}`) remained unported. (`236d3425` is iOS 27.2 hardcoded-vtable only and N/A on redfin iOS 16; `Depth16Unorm` and `HM_PREWARM=1` were already present.)
5. **GPU DCVS (`kern.sweet_gpu_dcvs=1`) unverified on `rgpu10a`**: Needed an apples-to-apples live A/B test with `kern.sweet_gpu_off_level=1` active.

## Goal

- Re-evaluate and optimize Maps and Safari on native HakiosMetal; promote proven safe switches globally (`*:`).
- Implement real `HM_PURGE=1` purgeable Metal memory + immortal memory-pressure dispatch source.
- Upgrade `hakios.metal.waiter` scheduling (`HM_WAITER_SCHED=follow`, default) to track submitting threads above prio 37 while preserving the `QOS_CLASS_USER_INTERACTIVE` floor.
- Backport upstream `09c12530` and `9fb61a08`.
- Live A/B test `kern.sweet_gpu_dcvs=1` and promote only if pacing has zero regressions.

## Steps

1. Baseline Maps and Safari on native HakiosMetal (`rgpu10a`) via kernel pacing ring + `tprobe` + `SWEET GPU 5s`.
2. A/B test Maps (`HM_GMEM=auto,128`, `HM_GMEM_DEPTH=1`, `HM_RT_CACHE=64`, `HM_RT_CACHE_IDLE_S=10`) and Safari (`HM_CA_B3A8=0` across WebKit.GPU/WebContent/MobileSafari) + global `*:` switch promotion.
3. Implement `09c12530`, `9fb61a08`, `HM_PURGE=1` (+ host unit test), and `HM_WAITER_SCHED=follow`; build `hmetal-mesa` and pass all host tests (A635 + A620).
4. Deploy via `state apply`; verify `tprobe`, `mosaic.sh` 16/16 pixel identity, `pa fpsbench` v4 (3x), and live GPU DCVS A/B (3x).
5. Run 10-minute smoke test, update docs and learnings, and merge `task/GPU-11` into `main`.

## Done when

- All host tests pass (0 failures) and `mosaic.sh` matches 16/16 golden cells.
- `tprobe` confirms `hakios.metal.waiter` at policy 2 / prio 54 in `backboardd` and prio 47 in `Maps`.
- Maps and Safari show clear native HakiosMetal pacing improvements with zero fallbacks and zero pool OOM refusals.
- `pa fpsbench` v4 (3x) and DCVS A/B (3x) completed and documented.
- 10-minute smoke test clean, `state diff` shows zero GPU-11 drift/temp overrides, docs regenerated, merged into `main`.

## Result log

### Code changes (`task/GPU-11`, commit `9f46e6e1`, build `builds/hmetal-mesa/task_GPU-11-9f46e6e16d/bench/HakiosMetal.bundle`)

- **Upstream backports**:
  - `phone/hmetal/upstream/src/compiler.cpp`: immortalized `gFeMemoLock`, `gFeMemoChanged`, `gFeMemo`, `gFeTranslating` (`09c12530`).
  - `phone/hmetal/bench/plugin.py`: zero ATX watermark `{0, 0}` (`9fb61a08`).
- **Purgeable Metal memory (`HM_PURGE=1` default)**:
  - `phone/hmetal/upstream/include/hakios-metal/hakios_metal.h`, `src/c_api.cpp`, `bench/plugin.py`: real `MTLPurgeableStateVolatile`/`Empty` backing discard with zero hot-path locks (`purge == nullptr` fast path), transparent `liveBuf`/`liveTex` re-materialization, sole-owner `use_count() == 1` in-flight safety, exposed-pointer guard on automatic `Volatile` purge, `hakios_metal_device_purge` / `hakios_metal_device_trim`, and immortal `static dispatch_source_t` (`DISPATCH_SOURCE_TYPE_MEMORYPRESSURE`, `WARN|CRITICAL`, ref `Droid-VM/NativeMetal` `86fd95c` & `46fdc91`).
  - `phone/hmetal/upstream/tests/c_api_test.cpp`: added `c_api_purgeable_buffer_and_texture_lifecycle` test.
- **Waiter scheduling (`HM_WAITER_SCHED=follow` default; `0`/`qos` restores prio 37)**:
  - `phone/hmetal/upstream/include/hakios-metal/command.hpp`, `src/command.cpp`: `hakios.metal.waiter` stays at >= `QOS_CLASS_USER_INTERACTIVE` (prio 37) and upgrades to match higher-priority submitting threads (policy 2 / prio 54 in `backboardd`, prio 47 in `Maps`).
- **Host tests**: `406/406` upstream, `16/16` transport, `216/216` e2e on both A635 and A620 — **0 failures**.

### State manifest (`state/redfin.toml`)

- Installed `builds/hmetal-mesa/task_GPU-11-9f46e6e16d/bench/HakiosMetal.bundle` (`HakiosMetal` sha256 `730801a1...`, 0 `cs_invalid_page` lines).
- Promoted proven safe `backboardd`-only switches globally (`*:`): `HM_CULL=2`, `HM_DEADFILL=2`, `HM_PLUG_FAST=1`, `HM_DRAW_SKIP=all`, `HM_NOUC=1`, `HM_XR_REUSE=1`, `HM_GMEM=auto`, `HM_MEMLESS=1`, `HM_UBWC_MEMLESS=1`.
- Fixed Safari/WebKit (`com.apple.WebKit.GPU`, `com.apple.WebKit.WebContent`, `MobileSafari`: `HM_CA_B3A8=0`, plus `com.apple.WebKit.GPU:HM_RT_CACHE_IDLE_S=10`).
- Tuned Maps (`Maps:HM_GMEM=auto,128`, `Maps:HM_GMEM_DEPTH=1`, `Maps:HM_RT_CACHE=64`, `Maps:HM_RT_CACHE_IDLE_S=10`): fits Maps' 42.2 MB MSAA + 14.1 MB depth/stencil targets inside the reuse cache to eliminate 1.5 GB/s pool thrashing and `ENOMEM` refusals while dropping idle targets 10 s after backgrounding.

### Verification on phone (`rgpu10a`, `kern.uuid E2610C69-160F-31AF-A7E0-8A115E9951A8`)

- **Pixel identity (`mosaic.sh`)**: `PASS [HM_TRACE=0] 16/16 cells exact pixel match vs golden(/tmp/gpu10-mosaic-golden.tsv)`.
- **Thread scheduling (`tprobe`)**:
  - `backboardd`: `hakios.metal.waiter` upgraded to **policy 2, base/cur 54** (matching `com.apple.coreanimation.display.primary` and `hakios.metal.defer`).
  - `Maps` (foreground): `hakios.metal.waiter` upgraded to **policy 1, base/cur 47** (matching Maps' UI/render threads).
- **Maps & Safari on native HakiosMetal** (`metal: all on hm`, kernel pacing ring):
  - **Safari**: baseline `on-time 82.7%`, `v2 131`, `hitch 35`, `stall 0`, `lost/s 179.3`, `gpu>vs 25.0%`, `gpu 9.0/26.0/43.5 ms` -> final **`on-time 90.9% (+8.2 pts)`**, **`v2 68 (-48%)`**, **`hitch 27 (-23%)`**, `stall 0`, **`lost/s 111.7 (-38%)`**, **`gpu>vs 13.9%`**, `gpu 8.3/20.2/41.7 ms`.
  - **Maps (warm)**: baseline `on-time 64.4%`, `hitch 112`, `stall 3`, `p95 44.4`, `lost/s 384.0` -> `gpu11-env1` (pre-pool pressure) `hitch 55`, `stall 0`, `p95 33.3`, `lost/s 337.5`, `max gpu 31.6 ms` -> under `HM_RT_CACHE=24` at high pool pressure hit 880 OOMs / 141 refused textures (`cold 44.4%`, `hitch 162`, `lost/s 505.7`; `warm 59.7%`, `hitch 115`) -> with `HM_RT_CACHE=64` + `HM_RT_CACHE_IDLE_S=10`: **0 refused textures/copies**, cold **`59.5% (+15.1 pts)`**, `hitch 88 (-46%)`, `stall 0`, `p95 33.3 ms`, `lost/s 376.6 (-26%)`; warm **`65.2%`**, **`hitch 77 (-31% vs base)`**, **`p95 33.3 ms`**, **`lost/s 342.7 (-11% vs base)`**.
- **UI v4 `pa fpsbench` (3x pooled, post-respring, `dcvs=0`)**:
  - `gpu11-p54` (`rgpu10a`, waiter prio 54 + global env + `HM_PURGE=1`) vs `gpu10-p1p3` (`rkmv01d`, waiter prio 37):
    - `open`: on-time **84.7% -> 86.6% (+1.9 pts)**, `thread` hitches **5 -> 0**, lost/s **159.6 -> 139.1**, max GPU **32.2 -> 23.8 ms**.
    - `close`: on-time **94.3% -> 96.3% (+2.0 pts)**, lost/s **54.4 -> 35.3**, p95 **22.2 -> 11.1 ms**.
    - `open2`: `thread` hitches **42 -> 26**, max GPU **26.9 -> 20.1 ms**.
    - `settings`: **98.8% -> 98.8%**, max GPU **5.6 -> 5.0 ms**.
    - `cc`: **83.6% -> 83.3%** (`gpu p50/p95 5.7/17.9` vs `5.7/18.2 ms`).
    - `pages`: **82.1%** (up from `rgpu10a-smoke` `80.1%`, vs `rkmv01d` `gpu10-p1p3` `83.8%`).
- **GPU DCVS (`kern.sweet_gpu_dcvs=1`) A/B — KEPT OFF (`0`)**:
  - Cold-boot (`gpu11-dcvs1` vs `rgpu10a-smoke`): `cc` regressed **84.0% -> 79.8% (-4.2 pts)**, `lost/s 220.0 -> 250.3`.
  - Matched post-respring (`gpu11-dcvs1-pr` vs `gpu11-p54`, 3x each, same session): `cc` regressed **83.3% -> 78.7% (-4.6 pts)** (`v2 272 -> 351`, `lost/s 245.2 -> 264.3`), `open` regressed **86.6% -> 83.4% (-3.2 pts)** (`lost/s 139.1 -> 165.2`), `pages` **82.1% -> 81.3%**.
  - Cause (`SWEET GPU DCVS 5s:`): between gestures >1 s apart (`boost_ms=1000`), DCVS drops to 400 MHz and the initial frame(s) of the next gesture execute during the 400 -> 625 MHz transition. Since `kern.sweet_gpu_off_level=1` (GPU-10) already power-gates idle GX (275 MHz on sleep) with zero mid-gesture ramp penalty, `kern.sweet_gpu_dcvs` remains `0` by default.
- 2026-12-04 22:15 GPU-11/antigravity [rgpu10a (E2610C69)]: merged (a2dcb4a4): HakiosMetal.bundle 9f46e6e16d (HM_PURGE=1 + immortal memory-pressure source, HM_WAITER_SCHED=follow prio 54/47, upstream 09c12530 + 9fb61a08), globalized safe *:/var/local/hmetal/env switches, Safari HM_CA_B3A8=0 (82.7%->90.9% on-time), Maps GMEM auto,128+depth+RT_CACHE=64/IDLE_S=10 (0 OOM refusals, hitches 112->77, p95 44.4->33.3 ms), mosaic 16/16 exact match, kern.sweet_gpu_dcvs=1 A/B-rejected (-4.6 pts CC, kept 0). Zero GPU-11 drift or temp overrides left on phone.
