# GPU-06: Fix graphical artefacts on app launch and app switcher preview edges

| | |
|---|---|
| State | done |
| Owner | GPU-06/gemini |
| Branch | `task/GPU-06` (worktree `~/wt/GPU-06`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (eliminates two long-standing visible UI artefacts + removes ~40 ms app-close GPU stall) / 2/5 |
| Phone use | light (snapshot inspection, repro tools, v4 bench, smoke test) |
| Owner needed | no |
| Depends on | GPU-05 merged (`HakiosMetal` `f7f37f0357`, `HM_UBWC_MEMLESS=1`) |
| Related | GPU-05 (`HM_UBWC_MEMLESS`), xnu 1314/1318/1319 (`kern.sweet_surf_coh`) |
| Kernel changes | none (uses existing `kern.sweet_surf_coh=2` mode in `rdsp01b`, persisted via `[sysctl]` in `state/redfin.toml`) |

## Problem

Owner-reported long-standing graphical artefacts visible in gallery screenshots (`pf:logs/gpu06-shots/IMG_0285..0295.PNG`, `1125x2436`):

1. **App Switcher preview edge line (`IMG_0295.PNG`)**: a sharp ~1–1.5 px opaque black `(0,0,0,1)` vertical line along the straight left edge of every App Switcher card preview (masked cleanly by the rounded corners; top, bottom, and right edges clean).
2. **Cold app-launch partial rendering artefacts (`IMG_0286`, `IMG_0287`, `IMG_0288`, `IMG_0290`, `IMG_0292`)**: diagonal edges lying on the exact full-screen quad diagonal `dx/dy = 1125/2436 ≈ 0.4618` combined with horizontal / slightly stepped bands and small cache-line specks when loading into cold (not-in-RAM) applications.

## Goal

Identify the exact root cause of both artefacts and fix them cleanly in the driver/state configuration without patching Apple binaries and without regressing GPU-01..GPU-05 performance optimisations.

## Root Causes

### 1. App Switcher left-edge black line — Apple `VideoToolbox` `VTMTS` `AllowLowQualityScaling` offset bug
- Decompressing SplashBoard `.ktx` (LZFSE-compressed ASTC 4x4) snapshots on disk showed that full-size `1125x2436` snapshots have pure white `VOID(255,255,255,255)` at `bx=0`, whereas downscaled `787x1705` snapshots had corrupted `RAW(...)` blocks at `bx=0` on `427/427` rows (with `bx=1..196` and top/bottom/right edges completely clean).
- `SpringBoard:HM_DD=1` and `HM_RD_DUMP` captured the exact compute dispatch creating the `787x1705` downscaled surface: `VTMTSComputeFunction` (`13x54x1` groups of `16x16x1`, `t0 = 1125x2436 fmt 80 BGRA8Unorm`, `t1 = 787x1705 fmt 53 R32Uint`, `t2 = 3x64 fmt 125`, stage `c87a11ff`, specialized with `fc[63]=5`, `fc[54]=1`, `kern` unused).
- Inspecting the `.rd` uniform buffer (`VTMTSScaleAndOffset`) revealed that when `AppleM2ScalerCSCDriver` is absent and `VTPixelTransferSession` is invoked with `AllowLowQualityScaling=true` (as SplashBoard does for App Switcher thumbnails), Apple's `VTMetalTransferSession` (`VTMTS`) selects a single-pass bilinear compute shader (`c87a11ff`) **yet still writes the 9-tap horizontal Lanczos filter offset into `src[0].affine.offset.x`**:
  - `scale = (1125/787 = 1.429479, 2436/1705 = 1.428739)`
  - `offset = (-3.28526048, 0.0)` (`0.5 * (1125/787) - 4.0 = 0xc05241b5`), alongside `numScaleWeightsPerRow = 9`, `numScaleRowsPerTable = 64`, and an unused `3x64` Lanczos table in `t2`.
  - The bilinear shader checks `src_x < extents.min_x (0.0)` and writes `backgroundColor = (0,0,0,1.0h)` (opaque black): `x=0` (`src_x = -2.5705`) and `x=1` (`src_x = -1.1410`) both fail the bounds check across all `1705/1705` rows (`0xff000000`), and the preview is shifted ~2.3 px right.
- A standalone repro (`VTPixelTransferSession` + `AllowLowQualityScaling=true`) reproduced the exact `1705/1705` black pixels at `x=0..1` identically on **both** `HakiosMetal` and `SweetMetal2` (Turnip/Vulkan) whenever `[MTLDevice supportsFeatureSet:1]` returns `YES`.
- When `[MTLDevice supportsFeatureSet:1]` returns `NO` for `VideoToolbox` (matching `SweetMetal2`'s default), `VTPixelTransferSession` routes to `VTPixelTransferNodeSoftware` (NEON CPU): pixel-accurate (`0/1705` black pixels), zero GPU ring contention during app close, and faster across all tested transfers:
  - `1125x2436 -> 787x1705` BGRA `AllowLowQualityScaling`: `38.90 ms` (GPU, buggy) -> `38.02 ms` (CPU, clean)
  - `1125x2436 -> 787x1705` BGRA HQ: `58.74 ms` (GPU) -> `31.86 ms` (CPU, **1.84x faster**)
  - `1920x1080` `420v -> BGRA`: `44.53 ms` (GPU) -> `2.41 ms` (CPU, **18.5x faster**)

### 2. Cold app-launch diagonal/stepped partial rendering artefacts — `kern.sweet_surf_coh=1` unwaited `IOSurfaceLock`
- Decompressing `Contacts`'s full-size `1125x2436` `@3x.ktx` on disk proved the top-left black triangle (`x < y * 1125/2436`) was baked directly into the SplashBoard `.ktx` file on disk.
- In `xnu/src/iokit/Kernel/arm/SweetSurfaceCoh.cpp` (patch 1319), default `kern.sweet_surf_coh=1` returns immediately from `sweet_surface_coh_lock()` when a GPU job writing the surface is still in flight — skipping **both** the GPU fence wait and `FlushPoC_DcacheRegion()` (`kern.sweet_surf_coh_stats` showed `2599+` unwaited locks of running jobs, dominated by `SpringBoard 1125x2436`, `backboardd 1125x2436`, and `PosterBoard 1125x2436`).
- When `SpringBoard` (`SplashBoard`) renders a cold-launch snapshot into a `1125x2436` IOSurface and immediately calls `IOSurfaceLock(kIOSurfaceLockReadOnly)` to CPU-ASTC-encode it, the CPU scan races the A620 rasterizing the two full-screen triangles (and reads stale uninvalidated CPU cache lines), permanently baking diagonal/stepped black boundaries and specks into `@3x.ktx`.
- Mode `2` (`kern.sweet_surf_coh=2`, already implemented in kernel `rdsp01b`) matches iOS semantics: `IOSurfaceLock` waits for the in-flight GPU write fence (<= 1 s, unless `kIOSurfaceLockAvoidSync`) and invalidates the CPU cache.

## Conclusion (2026-12-02, done)

**Fixes promoted to `state/redfin.toml` and `HakiosMetal` `task/GPU-06` `fc166227a3`:**

1. **`phone/hmetal/bench/plugin.py` (`HM_VTMTS`, default `0`)**: `-[HakiosMetalDevice supportsFeatureSet:]` returns `NO` when the caller's return address is inside `/VideoToolbox.framework/VideoToolbox` (same cached `dladdr` pattern as `HM_CA_B3A8`), forwarding all other callers to `super` unchanged. `HM_VTMTS=1` restores the old behaviour for A/B testing.
2. **`state/redfin.toml` `[sysctl]`**: promoted `"kern.sweet_surf_coh" = 2` (applied at every boot via `/var/local/sweet-sysctl.conf` and immediately via `state apply`), plus fixed hardcoded `kern.sweet_surf_coh=1` log text in `phone/hmetal/redfin/native_adreno_transport.cpp` to log the actual sysctl value `%d`.

**Verification:**

- **Host tests** (`builds/hmetal-mesa/task_GPU-06-fc166227a3/hmetal-host-tests.txt`):
  - `a635`: `404 tests, 0 failed checks`; `a620`: `404 tests, 0 failed checks`
  - `transport a635/a620`: `16 tests, 0 failed checks` each
  - `e2e a635/a620`: `216 tests, 0 failed checks, 16 skipped` each
- **On-device functional verification (`fc166227a3` + `kern.sweet_surf_coh=2`)**:
  - Standalone `vtmts_repro5`: default (`HM_VTMTS=0`) `nw(x0=0 x1=0 x2=0 x786=0)` (`0xffffffff`); `HM_VTMTS=1` reproduces `nw(x0=1705 x1=1705 x2=0)` (`0xff000000`); non-VideoToolbox callers (`devcaps`) still receive `supportsFeatureSet: 0 1 2 3 5 6 8 9 12 13` unchanged.
  - Live `SpringBoard` snapshot regeneration (App Store, Settings, Contacts): `SpringBoard.log` confirmed `GPU-06: VideoToolbox asked for supportsFeatureSet:1: NO` and zero `VTMTSComputeFunction` dispatches; all 5 newly generated downscaled `787x1705` `.ktx` snapshots had `0/427` corrupted blocks at `bx=0` (`VOID(255,255,255,255)` / `VOID(242,242,247,255)` / `VOID(0,0,0,255)`), and all 6 newly generated full `1125x2436` `.ktx` snapshots had zero diagonal/black-triangle artefacts.
  - `kern.sweet_surf_coh_stats`: `130` in-flight `IOSurfaceLock` waits (`1022.8 ms` total, `~7.9 ms` avg, `0` late, `0` new unwaited races after enabling mode 2).
- **v4 bench (`pa benchsum gpu05-memless1 gpu06-fix`, 3 runs each)**:
  - `close`: on-time `81.0% -> 86.4%`, hitches `8 -> 1`, `gpu>vs` `38.6% -> 21.4%`, GPU p95/max `20.6/61.9 -> 14.7/20.1 ms`, ring hitches `5 -> 0` (eliminating the ~40 ms `VTMTSComputeFunction` GPU ring stall during app close).
  - `close2`: on-time `80.9% -> 83.9%`, hitches `9 -> 1`, `gpu>vs` `34.0% -> 20.8%`, GPU p95/max `21.5/59.7 -> 14.4/18.5 ms`, ring hitches `7 -> 1`.
  - `pages`: on-time `78.0% -> 79.8%`, GPU p50 `6.7 -> 4.7 ms`, stalls `65 -> 12`.
  - `settings`: on-time `96.2% -> 98.1%`; `cc`: on-time `77.9% -> 77.6%`, GPU p50/p95 `7.1/24.7 -> 5.9/17.7 ms`.
  - Overall GPU busy `22.4% -> 19.2%`, GPU ms/frame `5.67 -> 4.89 ms`.
- **Smoke test (`smoke.sh gpu06-smoke`, 399 s after 12 min 3x `fpsbench`, >18 min continuous run)**:
  - `panic 0, CRASH 0, watchdog 0`, `metal: all on hm`, zero new Metal fallbacks, `backboardd`/`SpringBoard`/`CommCenter`/`wifid`/`mediaserverd` all up, `nettest` `HTTP 200`, `state diff: no drift (69 files, 9 bundles, 21 flags, 176 sysctls, 14 processes; retired 2, flashed 1)`, zero temp overrides.

## Result log
- 2026-12-02 01:45 mcp [rdsp01a (0944DF45)]: starting: inspected gallery screenshots IMG_0285..0295; catalogued two artefact classes (cold-launch diagonal/stepped partial quads and app switcher ~1.5px opaque black left edge line); beginning live reproduction and driver/kernel investigation
- 2026-12-02 10:06 GPU-06/gemini [rdsp01b (0944DF45)]: fixed both artefacts (HM_VTMTS=0 in HakiosMetal fc166227a3 + kern.sweet_surf_coh=2 in state/redfin.toml); verified 0/427 left-edge corruption and 0 cold-launch triangles, host tests 404/16/216 PASS (a635+a620), v4 bench close 81.0->86.4% (max GPU 61.9->20.1 ms), pages 78.0->79.8%, smoke 0 panic/CRASH, state diff no drift
- 2026-12-02 10:07 GPU-06/gemini [rdsp01a (0944DF45)]: merged: task/GPU-06 into main (5d65ce77). HM_VTMTS=0 default (HakiosMetal fc166227a3) + kern.sweet_surf_coh=2 (state/redfin.toml); verified 0/427 App Switcher left-edge corruption and 0 cold-launch triangles (130 IOSurfaceLock waits, 0 late); host tests 404/16/216 PASS (a635+a620); v4 bench close 81.0->86.4% (max GPU 61.9->20.1 ms), close2 80.9->83.9%, pages 78.0->79.8%; smoke 0 panic/CRASH; state diff no drift
- 2026-12-02 11:05 GPU-06/gemini [rdsp01b (0944DF45)]: owner-confirmed visually on device; promoted as default on main (`state/redfin.toml` + `HakiosMetal` `fc166227a3` + `kern.sweet_surf_coh=2`)
