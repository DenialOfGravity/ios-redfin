# GPU-41: Fix Notes PencilKit CAMetalLayer setPixelFormat crash and Maps/MapKit GPU pool OOM

| | |
|---|---|
| State | done |
| Owner | antigravity |
| Branch | `task/GPU-41` (worktree `~/wt/GPU-41`) |
| Priority | tier 3 of 4 (P2) |
| Value / complexity | 3/5 / 2/5 |
| Phone use | light (deploy & test Notes drawing mode, Maps + MapKit.SnapshotService, Google Maps vector tiles) |
| Owner needed | no |
| Depends on | nothing |
| Related | GPU-40, GPU-18 |
| Learnings | gpu, hmetal, metal, tooling |
| Visual check | yes |
| Kernel changes | none expected (userspace HakiosMetal / hmetal-mesa / env config) |

## Problem

Three GPU/Metal userspace issues were confirmed in the 2026-12-14 triage logs (`logs/triage-20261214/`):

1. **Notes (`MobileNotes`) crashes immediately when entering drawing mode (`SIGABRT`)**:
   - Crash logs `MobileNotes-100505.ips` and `MobileNotes-100511.ips`:
     `-[PKTiledCanvasView _drawingBegan:]` -> `-[PKMetalView initWithFrame:andPixelSize:pixelFormat:]` -> `-[CAMetalLayer setPixelFormat:]+404` throws `NSInvalidArgumentException` (`SIGABRT`).
   - Likely caused by `PencilKit` requesting a wide-color / 16-bit / extended pixel format (e.g. `MTLPixelFormatRGBA16Float` / `BGRA10_XR`) that `CAMetalLayer` rejects under `*:HM_CA_DEEP_FB=0` (`CAEnableDeepFramebuffer=false`) or HakiosMetal's advertised feature profile 1.

2. **GPU memory pool exhaustion -> `MapKit.SnapshotService` crash & `chronod` / `Maps` draw refusals**:
   - `MapKit-102344.ips` crashed with `VectorKit received null buffer from Metal` (`SIGABRT`).
   - `gpu-pool-dump.txt` showed the 920 MB GPU pool hit `919 MB` peak: `Maps[347]` held `287 MB` (peak `320 MB` per-process cap, `425` refusals), `backboardd` peaked at `391 MB`, `mediaserverd` at `254 MB`, causing `chronod` to hit `1,002` draw refusals.
   - Investigate pool reclamation/purgeable buffer eviction (`setPurgeableState` / empty-cache / background app trimming) and per-process cap/budgeting so `Maps` / `backboardd` don't starve `MapKit.SnapshotService` and widgets (`chronod`).

3. **Google Maps vector map tiles blank (labels and satellite mode render fine)** *(lower priority note)*:
   - Never previously verified; check for shader/pipeline/stencil/clip or texture format errors in `hmetal` / `oslog` when rendering Google Maps vector tiles while testing GPU changes.

## Goal

1. Notes (`MobileNotes`) enters PencilKit drawing mode and renders strokes without crashing (`CAMetalLayer setPixelFormat:`).
2. `Maps` + `MapKit.SnapshotService` + `chronod` operate comfortably within the GPU pool without null-buffer crashes or thousands of draw refusals.
3. Log-diagnose (and fix if straightforward) Google Maps vector tile rendering.

## Steps

1. Inspect `MobileNotes-100505.ips` and HakiosMetal's `CAMetalLayer` / pixel format / `HM_CA_DEEP_FB` handling to find the exact `MTLPixelFormat` `PencilKit` passes to `setPixelFormat:`.
2. Fix `CAMetalLayer` pixel format acceptance / `HM_CA_DEEP_FB` / PencilKit compatibility in HakiosMetal (or env config) and verify Notes drawing mode with a visual check (UBWC scanout off while capturing `pa shot`, reverted afterwards).
3. Inspect GPU pool allocator / purgeable reclamation and per-process retention (`Maps[347]` 287 MB / `backboardd` 391 MB) in `hmetal` / `xnu` kgsl/pool code; improve eviction or budgeting and verify `MapKit.SnapshotService` & `chronod` stop hitting OOM/refusals.
4. Check Google Maps vector tile rendering in `hmetal` logs / visual check; fix or file follow-up findings.
5. Run host tests, deploy, smoke test, and merge `task/GPU-41` into `main`.

## Done when

- Notes drawing mode works without crashing (verified visually).
- Opening Maps + Lock Screen / widgets (`chronod` / `MapKit.SnapshotService`) shows 0 null-buffer crashes and healthy GPU pool headroom.
- Google Maps vector tile cause is identified (and fixed if small).
- Merged into `main`.

## Stop and report if

- Fixing `HM_CA_DEEP_FB` / deep pixel formats regresses `backboardd` or UBWC scanout stability.

## Result log
- 2026-12-14 12:18 local [rtr-0071 (F5BFA842)]: Started GPU-41 on task/GPU-41 (~/wt/GPU-41). Read learnings: gpu (L1-L38, incl. L1 Maps RT cache, L5 GPU-08 XR10/Apple4+, L6 Maps lazy memoryless), hmetal (L13-L15), metal (L1-L5), tooling (L16-L18). Investigating Notes PencilKit CAMetalLayer setPixelFormat SIGABRT, Maps/MapKit GPU pool exhaustion, and Google Maps vector tiles.
- **2026-12-14 (antigravity)**: Completed `GPU-41` (`1eeb842171` built as `builds/hmetal-mesa/task_GPU-41-1eeb842171`, `HakiosMetal.bundle` installed on phone and manifest updated in `state/redfin.toml`):
  1. **Notes (`MobileNotes`) PencilKit drawing crash (3 linked causes fixed)**:
     - *Crash 1 (`-[CAMetalLayer setPixelFormat:]+404` `SIGABRT`)*: `PKWideGamutPixelFormatForCurrentDevice()` returns `550` (`MTLPixelFormatRGB10A8_2P_XR10`) on iPhone; `QuartzCore`'s `layer_private_check_pixel_format` checks `[device supportsExtendedXR10Formats]`. Because `m2shim` forces `HM_XR10=0`, `CAMetalLayer` threw `NSInvalidArgumentException`. Fixed in `HMPluginSpec.m` + `HMPluginDevice.m` (`hm_xr10_allow_cametallayer()`): returns `YES` and activates per-process `550`/`551` only when called from `-[CAMetalLayer setPixelFormat:]` / `layer_private_check_pixel_format` in a non-`backboardd` process (`HM_XR10_LAYER=0` opts out), leaving `backboardd` / `SpringBoard` `CA::OGL::MetalContext::create_surface` completely untouched.
     - *Offscreen canvas refusal (`texture.cpp:473`)*: PencilKit allocates an own-memory `2436x1125` `550` (`RGB10A8_2P_XR10`) render target, which `Texture::make` refused (`"served over a two-plane IOSurface alone"`), dropping every `sixChannelBlend_fragment` draw. Added own-memory two-plane `info->xr >= 5` layout in `texture.cpp` (`plan()` + `Texture::make()`, plane 0 + 64B-pitched alpha plane 1 with 4-row TP padding and 4096B alignment so `xrTarget()`, `xr_encode`, and `xr_decode` `fitsTp2d()` all succeed) + unit test `own_memory_rgb10a8_2p_xr10_allocates_two_planes`.
     - *Crash 2 (`Coherence/CRAssetManager.swift:368` `SIGTRAP` `EACCES`)*: On unsandboxed SWEET, `Coherence` walks up `isWritableFileAtPath:` from `MobileNotes`'s container until hitting `/private/var/mobile/Containers/Data` (`0755 root:mobile`) and tries to create `/private/var/mobile/Containers/Data/tmp/com.apple.coherence`. Fixed on phone with `mkdir -p /private/var/mobile/Containers/Data/tmp && chmod 1777 /private/var/mobile/Containers/Data/tmp`.
     - *Verified visually*: Fresh `MobileNotes` launch with **0** per-app env overrides -> `"Show Handwriting Tools"` -> 3 strokes drawn -> crisp black stroke rendered on canvas (`logs/shots/notes-draw-v2-1214-130353.png`), Undo enabled, **0** crashes, **0** `refused:` lines in `MobileNotes.log`. `HM_UBWC_DISPLAY=1` restored immediately after screenshot.
  2. **GPU memory pool exhaustion (`Maps` 287 MB -> `MapKit.SnapshotService` crash & `chronod` 1,002 refusals)**:
     - Root cause: `hakios_metal_device_trim()` (`c_api_resources.cpp:277`) only called `cacheDrop(0) + heapTrim(true)` and **never trimmed `CommandQueue`s**, leaving `31.5 MB` of `freeBuffers_` (`pieces`) and `27.7-67.0 MB` of `idle_` command stream BOs untouched; `CommandQueue::trim(true)` (`command.cpp:434`) also kept `8` idle command stream BOs even on forced trim; and `UIApplicationDidEnterBackgroundNotification` skipped full purge when `availMb >= 384` even though iOS suspends the process right after backgrounding.
     - Fix: Added `trimQueuesForGpu(*d->gpu, true)` to `hakios_metal_device_trim()`, set `keepStreams = 0` on forced `CommandQueue::trim(true)` (plus byte cap on >256 KB idle streams during non-forced idle trim), made `UIApplicationDidEnterBackgroundNotification` unconditionally call `hakios_metal_device_purge()`, and added unit test `device_trim_releases_queue_pieces_and_command_streams`.
     - *Verified live*: Fresh Apple Maps heavy pan/zoom -> backgrounding immediately logged `HM_PURGE: background (pool 349 MB free): purged 0 resources (0.00 MiB), trimmed 51.79 MiB` (up from `13.47 MiB` previously), `0` `refused:` lines, healthy pool headroom (`>334 MB` free).
  3. **Google Maps blank vector tiles (lower-priority diagnostic note)**:
     - Visually confirmed (`logs/shots/gmaps-default-1214-124311.png`): POI pins, street labels, 3D landmarks, and blue location dot render cleanly over a solid white background.
     - A/B tested with all HakiosMetal optimizations disabled (`HM_UBWC_RT=0`, `HM_CULL=0`, `HM_DEADFILL=0`, `HM_DRAW_SKIP=0`, `HM_GMEM=0`, `HM_BLEND_OPT=0`, fresh `maps` process, `logs/shots/gmaps-noopts-real-1214-124500.png`): still solid white, **0** `refused:` lines in `maps.log`.
     - Isolated to Google Maps' SPIRV-Cross/ANGLE vector-tile pipelines (`linked main0+main0`, `fragment stage` binding 38 resources with function constants `9=2 18=1` / `9=3 18=1`, vs 1-17 resources for labels/satellite). Left as a dedicated follow-up shader-semantics investigation rather than expanding `GPU-41` scope.
  4. **Tests & Regression**:
     - Host tests: `446/446` a620 unit tests, `18/18` transport tests, `222/222` e2e tests (`0` failures).
     - Combined P1 (`SYS-14`) + P2 (`GPU-41`) + P0 (`PWR-14`) check: `HM_UBWC_DISPLAY=1` restored, `backboardd` XR10 off, Wi-Fi `state 5` `tx 114448/114448 fail 0 rx 246397 rxdrop 0`, `panic 0`, `watchdog 0`, `0` new crashes since deploying `1eeb842171`.
- 2026-12-14 13:07 local [rtr-0071 (F5BFA842)]: GPU-41 merged locally into main: Notes PencilKit XR10 drawing fixed & visually verified (0 crashes, 0 refusals, 0 env overrides), Apple Maps background GPU pool trim increased 13.47 -> 51.79 MiB, Google Maps blank vector tiles diagnosed (0 refusals, 38-resource SPIRV-Cross shader). 446+18+222 host tests pass.
