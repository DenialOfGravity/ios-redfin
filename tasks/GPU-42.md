# GPU-42: Google Maps blank vector map tiles (labels and satellite render fine)

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/GPU-42` (worktree `~/wt/GPU-42`) |
| Priority | tier 3 of 4 |
| Value / complexity | 2/5 / 3/5 |
| Phone use | light (capture `HM_TRACE` / shader dumps from Google Maps, deploy & visually verify vector tiles) |
| Owner needed | no |
| Depends on | nothing |
| Related | GPU-41, GPU-18 |
| Learnings | gpu, hmetal, metal |
| Visual check | yes |
| Kernel changes | none expected (userspace HakiosMetal compiler/render-state) |

## Problem

In Google Maps (`com.google.Maps`, process `maps`), vector map tiles (roads, buildings, parks, water) render as a solid white background while POI icons, street labels, 3D landmarks, the blue location dot/cone, and Satellite mode tiles all render cleanly.

Diagnostic evidence already collected during `GPU-41` (2026-12-14):
- Visual captures: `logs/shots/gmaps-default-1214-124311.png` (default flags) and `logs/shots/gmaps-noopts-real-1214-124500.png` (all HakiosMetal optimizations disabled on a fresh `maps` process).
- **Ruled out**: disabling `HM_UBWC_RT=0`, `HM_CULL=0`, `HM_DEADFILL=0`, `HM_DRAW_SKIP=0`, `HM_GMEM=0`, and `HM_BLEND_OPT=0` does not restore vector tiles.
- **Zero refusals**: `/var/local/hmetal/log/maps.log` shows `0` `refused:` lines and `0` shader compile/link errors; only one `HM_ONCE` note (`a sampler was asked for with supportArgumentBuffers; this plug-in has no argument buffers, and the sampler is made for the encoder's -setSamplerState: alone`).
- **Isolated pipelines**: Google Maps' SPIRV-Cross/ANGLE vector-tile shaders link as `main0+main0` for pixel format `81` (`BGRA8Unorm_sRGB`) with `fragment stage` binding `38` resources and function constants `9=2 18=1` or `9=3 18=1` (compared to `1`–`17` fragment resources and `0` constants for the working labels and satellite tiles).

## Goal

Google Maps vector mode renders roads, parks, buildings, and water tiles accurately alongside labels and POIs, with zero regressions in Apple Maps or other Metal apps.

## Steps

1. Capture a short `HM_TRACE=2` trace and/or `metal_dump=fn:main0` bitcode + NIR/ir3 listing of Google Maps' 38-resource vector-tile pipelines (`constants 9=2 18=1` / `9=3 18=1`).
2. Inspect the issued vector-tile render passes and draws: check depth/stencil state (including stencil ref/mask/compare ops), blend state, viewport/scissor/clip planes, vertex descriptor / instancing / baseVertex / primitive restart, and sampler/texture/UBO bindings (especially whether `supportArgumentBuffers` or >16 resource bindings / UBO compaction from `GPU-18` drops or mis-binds vector-tile style/geometry tables).
3. Reproduce the failing draw or shader lowering in a focused `hmetal` host unit test (`compiler_test` / `render_test` / `drawcpu_test`).
4. Fix the root cause in `phone/hmetal/`, run the full `hmetal-mesa` host test suite, deploy `HakiosMetal.bundle`, and visually verify Google Maps vector mode (plus satellite mode & Apple Maps sanity check) with `HM_UBWC_DISPLAY=0` only during `pa shot` and reverted immediately after.
5. Update `state/redfin.toml`, record learnings, and merge `task/GPU-42` into `main`.

## Done when

- Google Maps vector map tiles (roads, buildings, parks, water) render cleanly in a visual check (`pa shot`).
- Host unit test reproduces and guards the fix; all `hmetal-mesa` host tests pass (`0` failures).
- No regressions in Apple Maps, Notes drawing, or `backboardd`.
- Merged into `main`.

## Stop and report if

- Google Maps vector tiles require an unsupported GPU feature with major architectural cost (e.g. full Tier-2 bindless argument buffers across arbitrary dynamic indices) rather than a targeted compiler/render-state fix.

## Result log
