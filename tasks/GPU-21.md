# GPU-21: Google Maps: map tiles not displayed (rendering or tile-load investigation)

| | |
|---|---|
| State | done |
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
- 2026-12-09 16:05 GPU-21/mcp [rsys10b-cold (4CDD48C0)]: OWNER ACTION: Root-caused blank Google Maps canvas to positional VAR0+ordinal VS->FS varying linkage when SPIRV-Cross/Filament FS omits earlier VS [[user(locnN)]] outputs (e.g. VS 2dfe86a3 locn0,4..10 -> FS d3cb2365 locn4..10 shifting all 6 bary inputs incl. flat int instance_index). Fixed by-name [[user(...)]]/generated(...) linkage in air_to_nir.c + compiler.cpp (task/GPU-21 7b7804b2..7399db46, cache format 6, mesa 25.0.7+354795c98661). Verified: A620+A635 MESA=1 430/430+17/17+220/220 PASS, 59/59 A635 fixtures identical, 444/444 CA pipelinelib pairs 0 mismatches, on-device mosaic.sh 16/16 exact across default/HM_GMEM=0/HM_GMEM=2, HakiosMetal.bundle mounted via GPU-21 overlay (sha 5ec5d1a5, no backboardd restart). Phone is passcode-locked: please unlock, open Google Maps, pan/zoom to confirm map tiles/roads/labels render cleanly, then I will run the 10-min smoke check, merge task/GPU-21 into main, apply state, and close GPU-21.
- 2026-12-09 17:23 GPU-21/mcp [rsys10b-cold (4CDD48C0)]: merged: task/GPU-21 (7b7804b2..22b0454a) into main; promoted HakiosMetal.bundle builds/hmetal-mesa/task_GPU-21-5f6d6784ff (sha 4b781cd3b515, mesa 25.0.7+f205b00b8960, cache format 6). Fixed blank Google Maps canvas and post-render Filament SIGABRT via (1) by-name [[user(...)]]/generated(...) VS->FS varying linkage in air_to_nir.c + compiler.cpp, (2) recursive AIR_VAL_PTR_SELECT pointer bitcast in air_to_nir.c, and (3) per-leaf NIR register lowering for value-only aggregate AIR_OP_PHI in air_to_nir.c. Verified: 1066/1066 Google Maps shaders compile (1017 MTLBs), A620+A635 MESA=1 431/431+17/17+220/220 PASS, 59/59 A635 fixtures identical, mosaic.sh 16/16 PASS (auto/GMEM=0/2), >12m live Google Maps foreground smoke on rsys10b-cold (4CDD48C0) with 7 linked main0+main0 pipelines, 0 refusals, 0 crashes, 0 A6xx faults; GPU-21 overlay dropped and state applied (0 HakiosMetal binary hash drift).
