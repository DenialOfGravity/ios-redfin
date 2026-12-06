# GPU-13: Fix Maps lazy memoryless MSAA stencil regression, eliminate HM_SPEC mask NIR-clone stalls, and add missing device capability queries

| | |
|---|---|
| State | done |
| Owner | antigravity |
| Branch | `task/GPU-13` (worktree `~/wt/GPU-13`) |
| Priority | P1 |
| Value / complexity | 5/5 / 2/5 |
| Phone use | heavy |
| Owner needed | no |
| Depends on | GPU-08, GPU-12 |
| Related | GPU-03, GPU-08, GPU-11, GPU-12, GPU-14 |
| Kernel changes | none |

## Problem

Sweeping all per-app `/var/local/hmetal/log/*.log` files and live kernel logs on `rtel12d` uncovered three concrete, high-impact `HakiosMetal` issues:

1. **Critical `Maps` regression from GPU-12 `HM_MEMLESS_LAZY=1` (`13,194–35,790+` refused draws)**:
   - `hakios_metal_texture_new_memoryless` (`c_api.cpp`) returned a lazy shell without calling `Texture::plan(...)` (missing `multisample && info->stencil`), and `HM_GPU12_EDITS` (`plugin.py`) entered an `if` branch that bypassed `HM_MSAA_FALLBACK` when `new_memoryless` returned `NULL`.
   - When `Maps` (`VectorKit`) requested a 4x MSAA `Depth32Float_Stencil8` (`260`) memoryless attachment, it received a lazy shell instead of falling back to 1-sample via `HM_MSAA_FALLBACK`. On first bind, `liveTex()` called `Texture::make()`, failed (`multisample && info->stencil`), and returned `nullptr`, dropping 13,194–21,765+ draws per session (`SolidRibbon`, `PolygonFill`, `PolygonSolidFill`, `DaVinci::ground_base`, `Glow`, `GlowAlpha`, `PatternedRibbon`, `Icon`, `GlyphWithNormalHalo`) with `refused: ... a stencil test with no stencil attachment`.
2. **`20–45 ms` NIR uber-shader clone on every `HM_SPEC` specialization hit (`com.apple.WebKit.GPU`, `backboardd`, `SpringBoard`)**:
   - `hakios_metal_program_specialize` (`c_api.cpp:2327`) called `knownControlMask(...)` directly, and both `knownControlMask(...)` and `knownReadMask(...)` (`compiler.cpp:2372, 2456`) acquired `CompileTurn` and called `translate(..., true, &m)` — cloning the entire 32,096-word NIR uber-shader (`20–25 ms`!) **before** checking `m->controlMasks` / `m->readMasks` or the disk cache (`knownControlMaskCached`). Even `from the memo` hits in `com.apple.WebKit.GPU.log` stalled for `38–45 ms` (`front end 20–25 ms`).
3. **Unimplemented Metal device capability queries (`MobileSlideShow`, `Measure`, `devcaps`)**:
   - `PhotosUICore` (`MobileSlideShow`) and `SceneKit` (`Measure`) logged `refused: -[HakiosMetalDevice supportsSampleCount:] is not implemented in this plug-in; it returns zeros`.
   - `devcaps` / compute callers logged `refused: -[HakiosMetalDevice maxThreadgroupMemoryLength] is not implemented in this plug-in; it returns zeros`.
4. **Historical `fallback.log` crash-trip audit (`AppStore`, `CollectionsPoster`) & `GPU-03` `pool_v2`**:
   - Verified `AppStore` runs cleanly on native `HakiosMetal` (0 refusals, 0 crashes, 0 fallbacks) and `CollectionsPoster` runs cleanly with 0 recent refusals/errors; `pool_v2` (`kern.sweet_gpu_pool_fit=1`, `kern.sweet_gpu_pool_drainall=1`, `PoolPurgeHook`, `HM_MEMLESS_LAZY`) is already active and stable. Remaining owner-decision / deeper follow-ups moved to [GPU-14](GPU-14.md).

## Implementation (`task/GPU-13` `1b215b06`, `HakiosMetal.bundle` sha `13cafafb5c07541c`)

- **`phone/hmetal/upstream/src/c_api.cpp`**:
  - `hakios_metal_texture_new_memoryless`: validates descriptors via `Texture::plan(desc, &fi, &pitch, &plannedBytes, &why)` + UBWC 2D compressed check before returning a lazy shell, guaranteeing 100% validation parity with `Texture::make` (so 4x MSAA `Depth32Float_Stencil8` fails cleanly at creation) and using exact `pitch` for `bytesPerRow`.
- **`phone/hmetal/bench/plugin.py`**:
  - `HM_GPU12_EDITS`: when `hakios_metal_texture_new_memoryless` returns `NULL` on a `MTLTextureType2DMultisample` descriptor with `hm_msaa_fallback() >= 1`, falls back to a 1-sample lazy memoryless `MTLTextureType2D` texture and sets `hmMsDown = [descriptor sampleCount]`. This lets `hm_msaa_pass` draw directly into `resolveTexture` (keeping the 44.3 MB 4x MSAA colour target at **0 bytes**) while the 1-sample `Depth32Float_Stencil8` attachment materializes cleanly via `HM_RT_CACHE`.
  - `HM_GPU13_EDITS`: implemented `-[HakiosMetalDevice supportsSampleCount:]` (`1, 2, 4`, matching `texture.cpp:1020`) and `-[HakiosMetalDevice maxThreadgroupMemoryLength]` (`32 KiB`, matching `compute.hpp:72` `kMaxSharedBytes`).
- **`phone/hmetal/upstream/src/compiler.cpp`**:
  - Added immortal RAM mask cache (`gMaskMemo`, guarded by `gFeMemoLock`) checked *before* `CompileTurn` / `translate()` in both `knownReadMask` and `knownControlMask`, followed by `knownReadMaskCached` / `knownControlMaskCached` (disk cache), and filing newly configured cache directories via `maskSave` (fast `access()` check when already filed). Eliminates the `20–25 ms` NIR clone on every `from the memo` / `from the cache` specialization call.
- **`phone/hmetal/upstream/tests/c_api_test.cpp`**:
  - Added `c_api_memless_lazy_validates_msaa_stencil` and `c_api_known_mask_fast_path`.

## Verification & Benchmarks (`rtel12d`, `kern.uuid 8B44402C-39D3-37DA-B171-588113F54FFB`)

### 1. Host Tests & Visual Gate
- **Host suite (`lb.sh build hmetal-mesa task/GPU-13`)**: **`410/410` unit**, **`16/16` transport**, **`216/216` e2e** on both **A635** and **A620** (**0 failures**).
- **`mosaic.sh`**: **`16/16`** exact pixel match.

### 2. Real App Verification (Before vs After on same boot)
- **`Maps`**:
  - Stencil draw refusals: **`21,765` (and `14,685`) -> `0`** (100% eliminated; `msaa fallback` downgrades 4x `Depth32Float_Stencil8` to 1-sample cleanly, all VectorKit ribbons/polygons/ground/glows/icons render intact).
  - GPU pool: **`15.8 MB`** (`textures 13.6 MB`, keeping the 44.3 MB 4x MSAA colour attachment at **0 bytes**).
- **`MobileSlideShow` (Photos)**:
  - `supportsSampleCount:` refusals: **`1 -> 0`**.
- **`MobileSafari` / `com.apple.WebKit.GPU`**:
  - Pacing: **`95.8%` on-time**, `hitch 4`, `stall 0`, `p95 11.1 ms`, `p99 22.2 ms`, **`lost/s 49.0 ms/s`**, `gpu>vs 6.8%` (up from `92.3–93.2%` / `77.8–94.8 ms/s` before).
- **`AppStore`**: launches and scrolls cleanly on native `HakiosMetal` (0 refusals, 0 fallbacks).

### 3. Full `pa fpsbench` v4 (`3x` runs: `gpu12-slumber` vs `gpu13`)

| Phase | `gpu12-slumber` on-time / hitch / stall / p95 / lost/s | `gpu13` on-time / hitch / stall / p95 / lost/s | Delta |
|---|---|---|---|
| `pages` | `83.9%` / `308` (`8.6/100`) / `11` / `44.4` / `247.2` | `83.7%` / **`270` (`7.7/100`)** / `14` / **`33.3`** / `247.1` | `p95 -11.1 ms`, hitches `-12%` |
| `open` | `86.0%` / `8` / `0` / `22.2` / `148.5` | **`90.6%`** / **`5`** / `1` / `22.2` / **`109.4`** | **`+4.6 pp`**, lost/s `-26%` |
| `close` | `94.5%` / `0` / `0` / `11.1` / `51.8` | **`96.9%`** / `0` / `0` / `11.1` / **`30.4`** | **`+2.4 pp`**, lost/s `-41%` |
| `open2` | `55.4%` / `13` (`8.8/100`) / `0` / `22.2` / `348.1` | **`73.0%`** / **`10` (`4.7/100`)** / `0` / `22.2` / **`241.0`** | **`+17.6 pp`**, lost/s `-31%` |
| `settings` | `98.4%` / `5` / `3` / `11.1` / `23.0` | **`98.9%`** / `7` / **`0`** / `11.1` / **`15.1`** | **`+0.5 pp`**, stalls `3 -> 0` |
| `close2` | `94.4%` / `1` / `0` / `11.1` / `54.8` | `90.9%` / `3` / `0` / `22.2` / `89.4` | -3.5 pp |
| `cc` | `82.4%` / `72` / `29` / `22.2` / `221.3` (`worst 100.0`) | **`83.0%`** / `73` / `32` / `22.2` / `222.3` (**`worst 88.9`**) | `+0.6 pp`, worst `-11.1 ms` |

### 4. Final Smoke Check
- `state diff`: **0 GPU-13 drift**, **0 GPU-13 temp overrides** (pre-existing STR-04 `appleid-construct` and MED-06 `RedwoodAudio` untouched).
- `metal: all on hm` (`HakiosMetal.bundle` `sha 13cafafb5c07541c`), `0` `cs_invalid_page`, `0` panics/GPU faults, `kern.sweet_gpu_dcvs=1` + `kern.sweet_gpu_slumber=1`, `backboardd`/`SpringBoard`/`CommCenter` running, `nettest` HTTPS 200 (289 ms).

## Result log
- 2026-12-05 05:18 GPU-13/owner [rtel12d (8B44402C)]: merged (ccb93171): HakiosMetal.bundle 1b215b0681 (sha 13cafafb5c07541c) — Maps stencil refusals 21,765->0 (15.8 MB pool), fast RAM/disk mask cache eliminating 20-45 ms HM_SPEC NIR clones, supportsSampleCount:/maxThreadgroupMemoryLength; Safari 95.8%, v4 open 90.6% / open2 73.0% (+17.6pp) / close 96.9% / settings 98.9% / pages p95 33.3 ms; follow-ups filed in GPU-14
