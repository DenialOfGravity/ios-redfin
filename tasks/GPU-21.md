# GPU-21: Google Maps: map tiles not displayed (rendering or tile-load investigation)

| | |
|---|---|
| State | doing |
| Owner | GPU-21/mcp |
| Branch | `task/GPU-21` (worktree `~/wt/GPU-21`) |
| Priority | tier 2 of 4 |
| Value / complexity | 3/5 (restores Google Maps tile/vector display) / 3/5 |
| Phone use | medium (Google Maps launch, `maps.log` / oslog / screenshot inspection, HakiosMetal or network/subsystem diagnosis) |
| Owner needed | optional (final eyeball check of Google Maps panning/zooming once fixed) |
| Depends on | nothing |
| Related | GPU-18 (merged `5b3c2dee`, fixed `ST6_UBO` 20-slot draw refusals), RES-02 (owner eyeball), GPU-16, DSP-07 |
| Kernel changes | none expected unless diagnosis points to a kernel/network/IOSurface bug (likely `HakiosMetal` or app/network layer) |

## Problem

During `RES-02` hands-on owner validation (2026-12-08) on `main` (with `DSP-07` `e3fb5cec` and `GPU-18` `5b3c2dee` merged), **Google Maps (`com.google.Maps`) still does not display map tiles** (blank map canvas).

In `GPU-18` (`c084586f`), `HakiosMetal` added dense UBO compaction for the A620 20-slot `ST6_UBO` limit and `MTLVertexStepFunctionConstant` support, which eliminated the `refused: ... 26 vertex and 26 fragment buffer slots` errors in `/var/local/hmetal/log/maps.log` (`0` draw refusals, `0` faults). However, eliminating the refusals alone did not make map tiles visible on screen.

The root cause is currently unknown and could be:
1. **Rendering (`HakiosMetal` / Metal):** silent draw/shader miscompilation, wrong UBO/constant-buffer slot remapping after compaction, `MTLVertexStepFunctionConstant` stride/offset bug, depth/stencil/blend/clear/scissor/viewport state, texture sampling/format/mipmap, or presentation/layer compositing.
2. **Non-rendering (tile loading / app layer):** network/TLS/HTTP2/gRPC tile fetch failure, auth/API key/device-check rejection, tile cache/SQLite/filesystem issue, or missing location/viewport initialization.

## Goal

Determine whether the missing map tiles in Google Maps are caused by a rendering bug (e.g. `HakiosMetal` draw/shader/UBO/texture/state) or a non-rendering issue (tile fetch/network/app/location), and fix it so map tiles, roads, buildings, and labels render cleanly while panning and zooming.

## Steps

1. Launch `com.google.Maps` on the phone, take a screenshot (`pa shot`), and capture `/var/local/hmetal/log/maps.log` plus `pa oslog` for `GoogleMaps` / `maps` (and `nsurlsessiond` / `mDNSResponder` if network-related).
2. Confirm whether Google Maps is actually receiving map tile data and issuing geometry/texture draws for map tiles (check draw counts, texture uploads, tile-cache files, and any network/TLS/HTTP errors in oslog).
3. If tile data is loaded and drawn: isolate the `HakiosMetal` rendering bug (inspect compacted UBO bindings, `MTLVertexStepFunctionConstant` fetch, shader IR/disassembly, render pass load/store/depth/blend state, or pixel readback of the map drawable).
4. If tile data is not loading: trace the failing network/auth/cache/location path and fix the underlying port gap (without patching Apple/Google binaries).
5. Verify map tiles render cleanly on-device across pan/zoom with `0` refusals, `0` faults, and `0` regressions in host tests / `mosaic.sh` (if `HakiosMetal` changed).

## Done when

- Root cause of missing map tiles is proven with evidence.
- Google Maps displays vector/raster map tiles, roads, and labels cleanly while panning and zooming (confirmed via screenshot and/or owner eyeball).
- Any `HakiosMetal` / kernel changes pass host tests, `mosaic.sh` (if GPU), and a 10-minute smoke test, and are merged into `main`.

## Stop and report if

- Google Maps fails tile loading due to a Google server-side attestation / DeviceCheck / Play Integrity-style rejection that cannot be resolved cleanly at the port layer.

## Result log
- 2026-12-08 RES-02/antigravity: Split out from `RES-02` after owner hands-on testing confirmed Google Maps still displays no map tiles despite `GPU-18` (`5b3c2dee`) eliminating `maps.log` draw refusals.
- 2026-12-09 11:45 GPU-21/mcp [rsys10b-cold (4CDD48C0)]: starting: launch Google Maps, capture screenshot/maps.log/oslog to determine tile fetch vs HakiosMetal rendering root cause
