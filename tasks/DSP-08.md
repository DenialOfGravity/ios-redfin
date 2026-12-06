# DSP-08: Native 90 Hz IOMobileFramebuffer timing advertisement (retire SweetFPS CADisplayLink swizzle)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/DSP-08` (worktree `~/wt/DSP-08`) |
| Priority | tier 3 of 4 |
| Category | Userland -> kernel |
| Value / complexity | 3/5 (eliminates global DYLD_INSERT_LIBRARIES injection of SweetFPS.dylib into every UI app and backboardd env overrides) / 3/5 |
| Phone use | light (research first, then RAM boot + v4 fpsbench / scroll-settle 90 Hz check) |
| Owner needed | no |
| Depends on | nothing |
| Related | DSP-05, DSP-07, KMV-08 |
| Kernel changes | commits on `task/DSP-08` in `xnu/src` (`SweetFramebuffer.cpp`, `kern_exec.c`) |

## Problem

From the 2026-12-06 kernel-completeness audit (`main` `82ba1b25`):
- Even though `SweetFramebuffer.cpp` drives the S6E3HC2 panel natively at 90 Hz (`sweetfb_hz=90`), two userland hacks are still active to keep animations at 90 Hz:
  1. `com.apple.backboardd.plist` sets custom `EnvironmentVariables`: `CA_FORCE_TIMER=1` and `CA_HEARTBEAT_RATE=90`.
  2. `xnu/src/bsd/kern/kern_exec.c:491-559` (active because boot-arg `sweetfbx=263` sets `0x100`) injects `DYLD_INSERT_LIBRARIES=/var/local/lib/SweetFPS.dylib` + `SWEET_FPS=2` into `SpringBoard` and **every app** (`/Applications/*`, `/var/containers/Bundle/Application/*`). Inside sandboxed apps (`/var/local/sweetfps` unreadable), `phone/fps/SweetFPS.m` swizzles `-[CADisplayLink setPreferredFramesPerSecond:]` and `setPreferredFrameRateRange:` to rewrite 60 fps requests to 90 fps.
- Meanwhile, `SweetFPS.dylib` also bundles `SweetTIDUI.m` (active only in `SpringBoard` for the Touch ID lock-screen padlock), optional `SweetHUD.m`, and dead cellular hooks (`SweetCell.m`/`SweetCT.m`/`SweetPIN.m`). Injecting a dylib into every third-party App Store app increases crash/compatibility risk and deviates from Apple-native userland.

## Goal

Determine whether advertising native 90 Hz / variable-refresh timing modes through `IOMobileFramebuffer` (`SweetFramebuffer.cpp` + ADT, matching iOS 16 ProMotion `IOMFBTimingMode` / `DisplayAttributes` properties) lets unmodified `backboardd`, `QuartzCore`, and `UIKit` run at 90 Hz natively (`UIScreen.maximumFramesPerSecond == 90`) without `CA_HEARTBEAT_RATE=90` or `SweetFPS.m`. If feasible, turn off `sweetfbx & 0x100` injection for apps (keeping `SweetTIDUI` / `SweetHUD` strictly opt-in / SpringBoard-only if still needed).

## Steps

1. Inspect `QuartzCore` / `UIKitCore` / `IOMobileFramebuffer.framework` in the iOS 16.7 shared cache (plus iPhone 13 Pro / iPad Pro ProMotion `IOMFB` properties) to see how `CADisplay` / `CA::WindowServer::IOMFBDisplay` discovers `maximumRefreshRate`, `heartbeatRate`, and `CADisplayLink` quantization intervals.
2. Check what `SweetFramebuffer.cpp` currently reports in `GetDisplaySize`, `GetTiming`, `GetDotPitch`, and registry properties (`display-timing-info`, `IOMFBTimingModes`, `minimumRefreshRate`/`maximumRefreshRate`), and whether `backboardd` honours them without `CA_FORCE_TIMER`/`CA_HEARTBEAT_RATE`.
3. Prototype native 90 Hz timing advertisement in `SweetFramebuffer.cpp` (behind a switch if risky), test with `sweetfbx` bit `0x100` cleared (no `SweetFPS.dylib` in apps) and verify scroll deceleration, page snap, and v4 `fpsbench` stay at 90 Hz without dropping to 30 Hz.
4. Separate any remaining SpringBoard-only UI tweak (`SweetTIDUI`) from app-wide `kern_exec.c` injection.

## Done when

Unmodified `backboardd` and apps run at 90 Hz (including UIKit settle animations, no 30 Hz drop) with zero `SweetFPS.dylib` injection in apps; v4 `fpsbench` shows no regression vs baseline.

## Stop and report if

iPhone X (`D22AP`) `UIKitCore` / `QuartzCore` hard-gates >60 Hz display links on device model or ProMotion entitlements that cannot be satisfied from `IOMobileFramebuffer` / ADT alone — document the exact gate in `tasks/DSP-08.md` and keep `SweetFPS.m` scoped cleanly.

## Result log
- 2026-12-06 18:06 DSP-08/antigravity [rtr-0009 (4C0FD015)]: Stop condition confirmed on D22AP (CADeviceSupportsAPT + UIKitCore MGIsDeviceOneOfType VRR gates; CA_FORCE_TIMER=1 A11 ChipID VBL gate); partial win verified & committed (4f3aa97e): retired CA_HEARTBEAT_RATE=90 from com.apple.backboardd.plist (dsp08/launchd.plist, rtr-0009 probe 90.00 Hz, v4 fpsbench zero regression)
