# DSP-12: Fix backboardd HDR tonemap crash (SweetSurface bulk attachments + state+0x28)

| | |
|---|---|
| State | done |
| Owner | DSP-12/antigravity |
| Branch | `task/DSP-12` (worktree `~/wt/DSP-12`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 (unblocks live HDR10/HLG video playback in Files/QuickLook/Photos without crashing backboardd/SpringBoard) / 1/5 |
| Phone use | light (RAM boot + live HDR10 playback check) |
| Owner needed | yes (visual check of HDR10 playback in Files/Photos) |
| Depends on | DSP-10 |
| Related | DSP-09, DSP-10 |
| Kernel changes | commits on `task/DSP-12` in `xnu/src` (`SweetSurface.cpp`) |

## Problem

Playing a real 10-bit HEVC Main10 HDR10 video (`Jellyfin-1080p-HDR10.mp4`, BT.2020 + PQ ST 2084) in iOS Files/QuickLook crashed `backboardd` (and took down SpringBoard, tripping HakiosMetal -> Turnip after 3 crashes) with `EXC_BAD_ACCESS` (`SIGSEGV` at `0x0`) in `CFDictionaryGetValue` called from `CA::HDRProcessorInternal::tonemap_surface_internal` (`QuartzCore + 0x1e25ac`).

Disassembly of iOS 16.7.16 `QuartzCore` + `IOSurface.framework` (`IOSurfaceClientCopyAllValues` at `0x1a3980dd8`) showed:
- `IOSurfaceClientCopyAllValues` checks `*(uint32_t *)(sharedState + 0x28)` first; if zero, it returns `NULL` immediately without calling `merge_bulk` (`0x1a3989ed0`) to materialize bulk attachments from `sharedState + 0x30`.
- `SweetSurface.cpp` wrote CICP `ColorPrimaries`/`TransferFunction` into `sharedState + 0x30` (causing `IOSurfaceGetBulkAttachments` to advertise PQ/BT.2020 and trigger `CA::HDRProcessorInternal`), but left `sharedState + 0x28 == 0` and only copied 4 of the 15 `SetBulkAttachments` bitmask fields (`bits 0..14`).

## Goal

Populate all 15 `SetBulkAttachments` fields (`bits 0..14`, including `MasteringDisplayColorVolume` at `+0x40` and `ContentLightLevelInfo` at `+0x58`) in `SweetSurface.cpp`, set `sharedState + 0x28` non-zero whenever bulk attachments are written (in `create()` or `sel 0x1b`), and verify `IOSurfaceCopyAllValues` returns a non-NULL dictionary and HDR10 playback runs cleanly without crashing `backboardd`.

## Steps

1. Update `xnu/src/iokit/Kernel/arm/SweetSurface.cpp` to copy all 15 masked `SetBulkAttachments` fields and mark `sharedState + 0x28` non-zero.
2. Build XNU (`rdsp12a`), clear tripped HakiosMetal fallback, RAM-boot, and verify `IOSurfaceCopyAllValues` + live HDR10 playback in Files/QuickLook with zero `backboardd` crashes.
3. Promote `rdsp12a` in `state/redfin.toml`, record learning, merge to `main`, and close out `DSP-12`.

## Done when

- `IOSurfaceCopyAllValues` returns a non-NULL dictionary containing the bulk HDR attachments.
- Playing `Jellyfin-1080p-HDR10.mp4` on the Pixel 5 succeeds without crashing `backboardd` or tripping HakiosMetal.

## Stop and report if

- `CA::HDRProcessorInternal` hits a secondary failure (e.g., Metal compute shader refusal or unsupported pixel format in HakiosMetal) after `IOSurfaceCopyAllValues` succeeds.

## Result log
- 2026-12-07 00:39 DSP-12/antigravity [rdsp10a (3DDB106E)]: starting: fix backboardd SIGSEGV in CA::HDRProcessorInternal::tonemap_surface_internal (IOSurfaceCopyAllValues returned NULL because state+0x28 stayed 0)
- 2026-12-07 11:44 DSP-12/antigravity [rdsp12a (525CD3C2)]: End-to-end 1080p 10-bit HEVC HDR10 playback in Files/QuickLook fixed and live-verified on promoted rdsp12a + HakiosMetal + vtvenus builds (18-22+ s zero-crash playback, 74.6 fps HW Main10 decode, exact colors, drift 0). Merged to main.
