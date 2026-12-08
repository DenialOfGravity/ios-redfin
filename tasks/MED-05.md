# MED-05: Camera: ultra-wide, flash and anti-banding validation

| | |
|---|---|
| State | done |
| Owner | MED-05/rorya |
| Branch | `task/MED-05` (worktree `~/wt/MED-05`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 2/5 |
| Estimate | 1-2 agent-days |
| Phone use | heavy |
| Owner needed | Owner: one bright-light anti-banding check and a flash photo in a dim room. |
| Depends on | nothing |
| Overlaps (coordinate) | MED-02 |
| Kernel changes | commits on `task/MED-05` in `xnu/src` |

## Read
- claude/redfin-status-2026-11-19-camera.md
- claude-docs/redfin-status-2026-11-19-camera-addendum2.md (on disk)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Back IMX363 and front IMX355 work through the IFE (preview ~25 fps, 4032x3024 stills). 10-30 priorities were the ultra-wide (IMX481) and the flash being detected by iOS: current status unknown. Flash photo not tested (automation can't drive the flash UI). 50 Hz anti-banding A/B pending in bright light.

## Goal
Know and fix: does iOS offer the 0.5x lens and use it; does the flash fire for a flash photo with correct exposure; no banding under 50 Hz lights.

## Steps
1. Check the Camera UI for the 0.5x control; if missing, find how the iPhone X model (no ultra-wide) limits it and whether our device can advertise a second back camera without patching apps (it may simply be impossible on the D22 identity: report).
2. Flash: camera-flashae2 flag exists; owner flash photo test.
3. Anti-banding: owner checks with the camera-antiband 50 flag on/off.

## Done when
Result table + fixes for what's fixable in the plug-in.

## Result log
- 2026-12-08 MED-05/rorya: **done** — Validated ultra-wide (IMX481), flash (`kern.sweet_cam_flashae2=1` + `REDWOOD_CAMERA_FLASH`), and 50 Hz anti-banding (`kern.sweet_cam_antiband=50`), and fixed a `MED-04d` × flash ring-buffer regression in `xnu/src/bsd/dev/sweet_cam.c` (`50ed996a`, booted `rmed05b`, `kern.uuid AED3A088-6F48-3A04-87D4-7D3FF9D1EDE2`, `0` panics; public-only `XNU_PRIVATE_OVERLAY=""` build verified clean, `ISA check ok`).

### Validation Result Table

| Area | Status | Findings & Evidence |
|---|---|---|
| **Ultra-wide (0.5× IMX481, sensor 3)** | **Sensor works; stock `0.5×` blocked by D22AP identity** | IMX481 streams cleanly via `/dev/redwood-camera`: **45/45 frames (0 skipped)** in photo mode 7 (`2328×1746 @ 30 fps`) and **60/60 frames (0 skipped, 60.2 fps)** in video mode 3 (`2328×1310 @ 60 fps`) with working AE/AWB/colour. Enabling `/private/var/local/camera-ultrawide` creates 3 streams in `RedwoodAudio.driver` (`kFigCapturePortType_BackFacingSuperWideCamera`), but CMCapture/AVFoundation silently drops the 3rd stream (`AVCaptureDeviceDiscoverySession` across all 7 device types still returns only Back Wide + Front). Verified in `/System/Library/PrivateFrameworks/CMCapture.framework/D22/AVCaptureSession.plist` and `CameraSetup.plist`: D22 (iPhone X) defines only Back Wide (`:0`), Back Telephoto (`:2`), Back Dual (`:3`), and Front (`:1`/`:99`/`:4`) — no `Back Ultra Wide` (`:5`) or `DualWide` exists, so stock `Camera.app` cannot offer `0.5×` under D22AP without patching apps/plists. Fallback `/private/var/local/camera-uw-as-back` with `keys` routes IMX481 onto `Back Camera` cleanly (`16` formats, `fov=94.5°`); an empty file loses all formats (`0` formats, missing D22 plist size keys). |
| **Flash (`kern.sweet_cam_flashae2=1` + `REDWOOD_CAMERA_FLASH`)** | **Pass (regression fixed in `sweet_cam.c`)** | Found regression with `kern.sweet_icp_pipe=1` (`MED-04d` default) on 12 MP (`4032×3024`) stills: each `read()` + userspace loop takes ~86 ms (~2.6 frames at 30 fps), stepping `seq` by `+2..+4`, while `sweet_cam.c` marked a single `b=1` `FLASH_LIT` frame, picked the newest slot in `camdev_read()`, and overwrote the oldest slot in the 3-slot ring at SOF (~33% missed-flash dark photo rate vs 5/5 clean with `sweet_icp_pipe=0`). Fixed in `xnu/src/bsd/dev/sweet_cam.c` (`50ed996a`): preserve an unread `FLASH_LIT` ring slot (<8 frames old) from DMA overwrite (leaving `next = -1` if the 3rd slot is busy in `PLACE_READING` so IFE rewrites the unlit writing slot instead) and prefer `FLASH_LIT` slots in `camdev_read()`. Verified on `rmed05b` (`kern.sweet_icp_pipe=1`): **10/10 (100%) automated main-flash captures, 0 missed**; **3/3 live stock `Camera.app` flash photos captured on Try 1** (`+2 +4 +5*`, `+3 +5*`, `+3 +5*`; metered `143.1`, `126.2`, `141.4` vs target `143.9`, `FLASH_LIT`). Owner confirmed dim-room flash photos look good. |
| **50 Hz Anti-banding (`kern.sweet_cam_antiband=50`)** | **Pass** | Compiled-in default is already `50` Hz. Verified exact 10 ms period lock (±4 µs) vs `antiband=0` on live IFE+IPE frames: mode 8 dim **`30.003 ms`** vs `33.174 ms`; mode 8 bright torch **`19.999 ms` / `10.004 ms`** vs `16.877 ms`; mode 0 dim **`59.996 ms`** vs `66.461 ms`. Owner confirmed bright 50 Hz indoor preview is band-free. |

### Follow-up observation (not blocking MED-05)
- During the owner's `Camera.app` session, pinching to zoom (`1.01× → 2.17× → 1.00×`) caused noticeable UI/preview slowdown while `mediaserverd` itself remained at `30.0 fps` (`154` frames / `5.14 s`) and scanout stayed at `90 Hz`; thermal was elevated (`71.7 °C` post-boot + `mobileassetd 95%`), `backboardd` GPU pool rose to `226 MB` (`552 MB` peak) for the zoom dial, and temporary `/private/var/local/camera-log` was logging `RegionOfInterestForCameraControls` / `AFWindowParams` / `AEWindowParams` ~60–90 lines/s (flag now removed). Worth profiling `Camera.app` zoom-dial UI/Metal perf separately if slowdown persists when cool without `camera-log`.
- 2026-12-08 09:27 MED-05/rorya [rmed05b (AED3A088)]: merged: c45a2020 (task/MED-05 bd3fe292 -> main; rmed05b verified, 10/10 + 3/3 Camera.app flash, 50 Hz antiband pass, IMX481 D22AP limit documented)
