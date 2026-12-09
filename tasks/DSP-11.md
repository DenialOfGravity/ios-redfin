# DSP-11: SweetControl UI toggles for Display Zoom canvas presets and DMA2 hardware rounded corners

| | |
|---|---|
| State | done |
| Owner | DSP-11/mcp |
| Branch | `task/DSP-11` (worktree `~/wt/DSP-11`) |
| Priority | tier 4 of 4 |
| Category | Display / UI / App |
| Value / complexity | 3/5 (on-device UI in SweetControl.app for DSP-09 Display Zoom 320/360/375/390 pt presets and DMA2 HW rounded corners) / 2/5 |
| Phone use | light (deploy updated `SweetControl.app` + live toggle verification) |
| Owner needed | optional (eyeball check of SweetControl UI & switching presets on-device) |
| Depends on | DSP-09 (merged `0ddcacd4`, `rdsp09a`) |
| Related | DSP-09, KMV-05 |
| Kernel changes | none expected (uses existing `p canvas`, `IOMobileFramebufferSetCanvasSize` sel 53, and `p scanout corners 0|1` / sysctl or `sweetctl` hooks if needed) |

## Problem

`DSP-09` added two user-facing display controls in `AppleCLCD`:

1. **Dynamic logical canvas / Display Zoom** (`320 pt` `960x2080`, `360 pt` `1080x2340` 1:1 bypass, `375 pt` `1125x2436` default, `390 pt` `1170x2532` more space) via `_IOMobileFramebufferSetCanvasSize` (`sel 53`), `p canvas`, and `sweetfb_canvas` — because stock iOS 16.7 Settings → Display & Brightness → Display Zoom is hard-gated off on `D22AP` by MobileGestalt key `ILaGO+KV5JAOq7Q5GEwbWQ`.
2. **Opt-in zero-CPU DMA2 SmartDMA hardware rounded corners** (`p scanout corners 0|1` / `sweetcorners=1`), currently only toggleable over SSH/poke.

Exposing both cleanly in `SweetControl.app` (with optional persistence across `backboardd` restart / clear respring prompt for Display Zoom) lets the user switch Display Zoom and hardware rounded corners directly on the phone without a PC.

## Goal

Add a Display section (or controls under the existing Display section) in `SweetControl.app` for:
- **Display Zoom / Logical Canvas** picker (`320 pt Larger Text`, `360 pt Native 1:1`, `375 pt Standard`, `390 pt More Space`) that applies via `IOMobileFramebufferSetCanvasSize` (or `sweetctl`/`p canvas`) and restarts `backboardd` cleanly on confirmation.
- **Hardware Rounded Corners (DMA2)** toggle (`On` / `Off`) backed by `p scanout corners 0|1` (or a clean kernel sysctl if preferred so SweetControl can read current state without parsing klog).

## Steps

1. Inspect `SweetControl.app` source (in `phone/` / `sweetcontrol`) and how it talks to `sweetctl` / sysctls / `IOMobileFramebuffer`.
2. Add readback (if needed, e.g. tiny sysctl or `IOMobileFramebuffer` property read for current canvas size & `hw-corners` state) and wire the Display Zoom picker + Hardware Rounded Corners switch in `SweetControl.app`.
3. Build, deploy to `/Applications/SweetControl.app` via `state apply` / manifest update, and verify toggling both controls on-device without crashes or drift.
4. Update `state/redfin.toml` and merge `task/DSP-11` into `main`.

## Done when

- `SweetControl.app` displays current Display Zoom preset (`320/360/375/390 pt`) and Hardware Rounded Corners state, and switching either works cleanly on-device.
- `state/redfin.toml` updated with zero drift and `task/DSP-11` merged to `main`.

## Stop and report if

- `SweetControl.app` lacks entitlement/permission to invoke `IOMobileFramebufferSetCanvasSize` or `sweetctl` without adding an unexpected privilege escalation.

## Result log
- 2026-12-08 21:58 DSP-11/mcp [rsv05c (68A93C14)]: starting: inspecting SweetControl.app, sweetctl, and AppleCLCD canvas/corners hooks
- 2026-12-09 07:44 DSP-11/mcp [rsv05c (68A93C14)]: merged: task/DSP-11 (e4d0a44f, f0c42266; builds/userland/task_DSP-11-e4d0a44f04) into main; promoted /var/local/bin/sweetctl (4755, sha 300f47f3184f), /var/local/sweetctl/knobs.json (644, sha 4eb73f53c6c1), and /Applications/SweetControl.app in state/redfin.toml (0 DSP-11 drift, overlay dropped cleanly). Added `sweetctl canvas [320|360|375|390 | W H] [--render]` (IOMobileFramebuffer sel 8/53 + atomic intent-marked backboardd restart) and `sweetctl corners [0|1]` (loopback UDP 5141 `p scanout corners` + /var/tmp/sweetctl.corners boot-scoped readback), plus SweetControl.app Display Zoom picker (with confirmation alert) and DMA2 Hardware Rounded Corners live switch. Verified live on rsv05c (68A93C14, up 9h50m, panic 0, cs_invalid_page 0, metal: all on hm): DMA2 corners 0->1->0 (pmemsnap dma0 + dma2 + dma2_rec1 3-layer stage, 0 us CPU, 148/148 hw frames) and Display Zoom 375->360->375 pt (1080x2340 ds=0 <-> 1125x2436 ds=1, HTTPS 200). Left on phone: none.
