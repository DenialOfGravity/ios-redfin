# GPU-12: HakiosMetal OOM purge recovery, memoryless MSAA/depth, dormant switch A/B, GMU slumber and DCVS v2

| | |
|---|---|
| State | done |
| Owner | antigravity |
| Branch | `task/GPU-12` (worktree `~/wt/GPU-12`) |
| Priority | P1 |
| Value / complexity | 5/5 / 2/5 |
| Phone use | heavy |
| Owner needed | no |
| Depends on | GPU-11 |
| Related | GPU-03, GPU-05, GPU-10, GPU-11 |
| Kernel changes | none (promoted existing `kern.sweet_gpu_dcvs=1`, `kern.sweet_gpu_dcvs_floor=625`, `kern.sweet_gpu_slumber=1` in `state/redfin.toml`) |

## Problem

1. **Unused per-frame memoryless MSAA/depth allocations (`Maps`)**: `HM_MEMLESS_LOG=1` on `Maps` revealed that every frame Maps creates a `1125x2436` `BGRA8Unorm_sRGB` 4x MSAA (`44,277,760` B) + `Depth32Float_Stencil8` 4x MSAA (`14,118,912` B) `MTLStorageModeMemoryless` texture pair (`58.4 MB/frame`) that is never bound during 2D map panning. On Apple Silicon, `MTLStorageModeMemoryless` allocates 0 bytes; `HakiosMetal` eagerly allocated 58.4 MB of GPU pool per frame.
2. **GPU pool `ENOMEM` did not invoke `HM_PURGE`**: When `gpu.newBo()` failed with `ENOMEM`, `newBuffer()` (`command.cpp`) only called `trimAllQueues(true)` (idle pool / RT cache) and did not purge `MTLPurgeableStateVolatile` resources registered under `HM_PURGE=1`.
3. **Screen-off GPU power & DCVS trade-off**: GPU-10 locked screen-off OPP to `275 MHz` (`off_level=1`), leaving GX/CX powered. `kern.sweet_gpu_slumber=1` (full GX+CX rail collapse on screen-off) only executes inside the DCVS thread (`dcvs_on & 1`), while GPU-11 showed default `dcvs=1` (`floor=400`) regressed `cc` by `-4.6 pts` from `400 -> 625 MHz` inter-gesture ramps.
4. **Dormant switch audit**: Verify `HM_HEAP` and `HM_GMEM_COVERED` status.

## Goal

- Wire `HM_PURGE` volatile resource purging into `newBuffer()`'s GPU pool `ENOMEM` retry path.
- Defer GPU BO allocation for `MTLStorageModeMemoryless` 2D and 2DMultisample textures until first bind (`HM_MEMLESS_LAZY=1` default).
- Audit dormant switches (`HM_HEAP`, `HM_GMEM_COVERED`).
- Validate `kern.sweet_gpu_dcvs=1` + `kern.sweet_gpu_dcvs_floor=625` + `kern.sweet_gpu_slumber=1` (locked 625 MHz screen-on with zero mid-gesture ramp, full `cx=0 gx=0` GX+CX rail collapse 1 s after screen-off) across sleep/wake stress cycles and 3x `pa fpsbench` v4.

## Result log

### Code changes (`task/GPU-12`, commit `dc8ac9d5`, build `builds/hmetal-mesa/task_GPU-12-dc8ac9d594/bench/HakiosMetal.bundle`)

- **OOM volatile purge hook (`command.hpp`, `command.cpp`, `c_api.cpp`)**: Added `PoolPurgeHook` (`setPoolPurgeHook` / `runPoolPurgeHook`) invoked by `newBuffer()` when `gpu.newBo()` still returns `nullptr` after `trimAllQueues(true)`; purges eligible `MTLPurgeableStateVolatile` buffers/textures on the device, re-trims, and retries allocation.
- **Lazy memoryless textures (`hakios_metal.h`, `c_api.cpp`, `plugin.py`, `c_api_test.cpp`)**: Added `HM_MEMLESS_LAZY=1` (default) via `hakios_metal_texture_new_memoryless`. Creating `MTLStorageModeMemoryless` 2D/2DMultisample textures allocates 0 GPU bytes until first bind (`liveTex()` materializes transparently with lock-free acquire fast path afterwards; all draw/dispatch/render-pass bind sites updated to use `liveTex`/`liveBuf`). Added `c_api_memoryless_lazy_texture_lifecycle` host unit test.
- **Host tests**: `407/407` upstream, `16/16` transport, `216/216` e2e on both A635 and A620 — **0 failures**.

### Verification on phone (`rtel12d`, `kern.uuid 8B44402C-39D3-37DA-B171-588113F54FFB`, `metal: all on hm`)

- **Dormant switch audit**:
  - `HM_HEAP` (`gpu.hpp:293`, `HeapConfig::on = true`) is already enabled by default.
  - `HM_GMEM_COVERED=1` was already A/B-rejected in GPU-03 (`pages` `72.9% -> 53.6%`, `settings` `97.1% -> 62.4%` from CP tile replay) — kept off (`0`).
- **Pixel identity (`mosaic.sh`)**: `PASS 16/16 cells exact pixel match vs golden(/tmp/gpu10-mosaic-golden.tsv)` for both `HM_MEMLESS_LAZY=1` (default) and `HM_MEMLESS_LAZY=0`.
- **Maps cold-launch pacing & GPU pool (`HM_MEMLESS_LAZY=1`)**:
  - Kernel BO allocs dropped **6.8x** (`1858 -> 274`).
  - Median GPU frame time halved (`11.7 -> 6.4 ms`), `gpu>vs` dropped (`51.9% -> 31.1%`), `on-time` jumped to **`68.0%`** (`hitch 59`, `p95 33.3 ms`, `lost/s 335.9` — best Maps result recorded on redfin).
- **GMU Slumber stress test (`kern.sweet_gpu_dcvs=1`, `kern.sweet_gpu_dcvs_floor=625`, `kern.sweet_gpu_slumber=1`)**:
  - **14/14 consecutive sleep/wake-into-swipe cycles passed** (`slumbers=14 wakes=14 errs=0`, `cx=0 gx=0` on sleep, `cx=1 gx=1` on wake in **`295–298 ms`**, `625 MHz` screen-on, `275 MHz` + GX/CX collapsed screen-off).
- **UI v4 `pa fpsbench` (`gpu12-slumber` 3x pooled vs `gpu11-p54` and `gpu11-dcvs1-pr`, post-respring)**:
  - `pages`: **`83.9%`** on-time (vs `82.1%` `gpu11-p54`, `81.3%` `floor=400`), **stalls `134 -> 11` (-92%)**, `thread` hitches **`257 -> 121` (-53%)**, `p95/p99` **`55.6/88.9 -> 44.4/55.6 ms`**, **`lost/s 348.2 -> 247.2` (-29%)**.
  - `open2`: **`55.4%`** (vs `47.1%`, **`+8.3 pts`**), `hitch 35 -> 13` (-63%), `p95 33.3 -> 22.2 ms`, `lost/s 430.0 -> 348.1`.
  - `cc`: **`82.4%`** (fully recovered from `78.7%` under `floor=400`), **stalls `50 -> 29` (-42%)**, **`lost/s 245.2 -> 221.3` (-10% better than `dcvs=0`)**.
  - `open`: **`86.0%`** (`stalls 0`, `gpu>vs 38.1% -> 34.6%`, max GPU `23.4 ms`).
  - `settings`: `98.4%`; `close`: `94.5%`; `close2`: `94.4%` (`gpu p95 11.0 -> 9.8 ms`).
  - `SWEET GPU DCVS 5s`: `625:5046 ms | switches 0 | floor 625 | src gmu` (zero mid-gesture frequency switches while awake).
- 2026-12-05 00:18 GPU-12/antigravity [rtel12d (8B44402C)]: merged (0d7f12d5): HakiosMetal.bundle dc8ac9d594 (PoolPurgeHook OOM volatile purge + HM_MEMLESS_LAZY=1 zero-BO lazy memoryless textures: Maps allocs 6.8x lower, median GPU 11.7->6.4 ms, on-time 68.0%, mosaic 16/16), promoted kern.sweet_gpu_dcvs=1 + floor=625 + kern.sweet_gpu_slumber=1 (14/14 GX+CX collapse cycles 0 errs, 295-298 ms wake; v4 bench pages 83.9% / stalls 134->11 / lost/s 348->247, open2 47.1->55.4%, cc 82.4% / lost/s 245->221). Zero GPU-12 drift or temp overrides left on phone.
