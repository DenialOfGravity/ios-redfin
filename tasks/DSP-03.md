# DSP-03: Center Control Center portrait grid at native 1080x2340 (360 pt)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | none (superseded by DSP-04) |
| Priority | - |
| Value / complexity | 1/5 (superseded at 375 pt) / 1/5 |
| Phone use | none |
| Owner needed | no |
| Depends on | DSP-02 |
| Related | DSP-02, DSP-04, DSP-05 |
| Kernel changes | none |

## Problem
Under native `1080x2340 @3x` (`360x780 pt`), `ControlCenterUI` hits its `< 375 pt` (iPhone SE `320 pt`) layout bucket:
- `_CCUIPortraitGridLayoutSideMargin` returns `16 pt` (`48 px`) instead of `27 pt`.
- `_CCUIItemEdgeSize` / spacing produce a `290 pt` (`870 px`) wide grid.
- In portrait mode (`orientation` 1 or 2), `-[CCUIOverlayStatusBarPresentationProvider _edgeInsetsForContentSize:withinBounds:contentEdgeInsets:orientation:]` anchors directly to `contentEdgeInsets.left = 16 pt` instead of horizontally centering (unlike landscape, which computes `0.5 * (boundsWidth - contentWidth)`), leaving `54 pt` (`162 px`) blank on the right.

## Proposed Fix (Zero Apple Binary Patching)
Small SpringBoard `DYLD_INSERT_LIBRARIES` ObjC swizzle shim (installed under `/var/local` and managed via `state/redfin.toml`):
- Swizzle `-[CCUIOverlayStatusBarPresentationProvider _edgeInsetsForContentSize:withinBounds:contentEdgeInsets:orientation:]`.
- When `bounds.size.width == 360.0` (native `1080x2340 @3x`) and portrait (`orientation == 1 || orientation == 2`), compute symmetric horizontal inset `floor((bounds.size.width - contentSize.width) * 0.5)` (`~35 pt`) so the Control Center grid centers cleanly.
- No-op on `375 pt` (`1125x2436`) fallback.

## Verification
- Visual `pa shot` of Control Center in portrait on native `1080x2340` confirming symmetric left/right margins (`~105 px` each side) and responsive touch targets on all tiles/sliders.
- Confirm no regressions on `1125x2436` fallback and 0 SpringBoard crashes.

## Result log
- 2026-12-05 20:03 DSP-05/gemini [rdsp04b (C2A1817F)]: superseded at 375 pt (DSP-04 rdsp04b): Control Center grid has symmetric left/right margins natively (logs/shots/dsp05-cc-375pt-1205-200259.png); proposed SpringBoard swizzle also breaks AGENTS.md rule against patching Apple binaries; /var/mobile/Library/Preferences/com.apple.UIKit.plist restored from .dsp02-orig
