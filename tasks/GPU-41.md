# GPU-41: Fix Notes PencilKit CAMetalLayer setPixelFormat crash and Maps/MapKit GPU pool OOM

| | |
|---|---|
| State | doing |
| Owner | local |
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
