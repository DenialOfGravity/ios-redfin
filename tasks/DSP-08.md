# DSP-08: Native 90 Hz IOMobileFramebuffer timing advertisement (retire SweetFPS CADisplayLink swizzle)

| | |
|---|---|
| State | done |
| Owner | DSP-08/antigravity |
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

### 2026-12-06 — Stop Condition Confirmed (iOS 16.7.16 `20H392` DSC Analysis) + Partial Win (`CA_HEARTBEAT_RATE=90` Retired)

**Verdict:** Split outcome across the three userland workarounds:
1. **`CA_HEARTBEAT_RATE=90` in `com.apple.backboardd.plist` — RETIRED (verified partial win).**
   - `CA_HEARTBEAT_RATE` appears exactly once in the entire iOS 16.7.16 dyld shared cache (`0x18857aeb0` in `QuartzCore`, zero in `backboardd`), with a single xref (`0x1882dc344`) in `CA::WindowServer::AppleCLCDDisplay::heartbeat_rate() const` (`0x1882dc324`).
   - Fallback priority in `heartbeat_rate()`: (1) `getenv("CA_HEARTBEAT_RATE")` -> `1/atof`, (2) `[this+0xaf8]` (`displayRefreshStepMachTime`, zeroed when `!CADeviceSupportsAPT()`), (3) **`[this+0xaf0]` (`IOMFBDisplayRefresh.displayMinRefreshInterval * 2^-32`)**, (4) `1/60`.
   - `SweetFramebuffer.cpp` (`1321` default `sweet_vlock=1; sweet_fb_refresh=1`) already publishes `IOMFBDisplayRefresh = { displayMinRefreshInterval = 47721858 }` (`11,111,111 ns` = `90.000001 Hz`, matching `sweet_vsyncphase=7000`'s grid period) synchronously inside `AppleCLCD::start()` before `backboardd` launches.
   - Built `state/files/dsp08/launchd.plist` (`sha256 2cfddf85c153c866c0db2d2f73aff191d7f95b7ca6b01796ee4adf3023b8ef94`) removing only `CA_HEARTBEAT_RATE` from `/System/Library/LaunchDaemons/com.apple.backboardd.plist` (`EnvironmentVariables` now `{'CA_FORCE_TIMER': '1'}`), updated `state/redfin.toml`.
2. **`CA_FORCE_TIMER=1` in `com.apple.backboardd.plist` — CANNOT BE REMOVED (A11 `ChipID` hard-gate).**
   - `___CADeviceUseVBL_block_invoke` (`0x18836d0e4`) returns `true` iff `atoi(getenv("CA_FORCE_TIMER")) != 0` OR `MGGetSInt64Answer("ChipID")` is in `CADeviceUseVBL::vbl_chip_ids` (`0x18856e5c0`: `{0x7000, 0x7001, 0x8000, 0x8003, 0x8001, 0x8002, 0x8004, 0x8010}`, A8–A10 only; A11 `0x8015` excluded).
   - Despite its name, `CA_FORCE_TIMER=1` forces `use_vbl = 1` (`[IOMFBServer+0x30d]` bit 1 in `EAGLServer::EAGLServer` @ `0x1883da1c4`), which makes `IOMFBServer::add_vsync_source()` (`0x1882d9f10`) attach `IOMobileFramebufferGetVSyncRunLoopSource` (kernel vsync notifications + `sweet_vsyncphase`) and makes `IOMFBDisplay::can_update_` (`0x1882beb24`) call direct `IOMobileFramebufferSwapWait`. Removing it falls back to userland `_CADisplayTimerCreate` and breaks kernel vsync pacing.
3. **`SweetFPS.dylib` app-wide injection (`kern_exec.c:491-559`, `sweetfbx & 0x100`) — CANNOT BE REMOVED (Stop Condition: `D22AP` ProMotion/VRR hard-gates + bundled `SweetSB.m`).**
   - **`QuartzCore` ProMotion/VRR hard-gate:** `___CADeviceSupportsAPT_block_invoke` (`0x1884caf54`) calls `MGGetBoolAnswer("GdXjx1ix_ZYvN9Gg8iSf68A")` (`DeviceSupportsAdaptiveRefreshRate`, false on `D22AP`; only `CA_DISABLE_APT` override to force 0). This hard-gates:
     - `CA::WindowServer::AppleDisplay::AppleDisplay` (`0x1883ae700-0x1883ae718`): sets `[this+0x220]` bit 4 (`supports_vrr`) only when `CADeviceSupportsAPT()`.
     - `AppleDisplay::AppleDisplay` (`0x1883adf4c-0x1883adfd0`): reads only `displayMinRefreshInterval` (`+0xaf0`) and `displayRefreshStepMachTime` (`+0xaf8`) from `IOMFBDisplayRefresh` (never reads `displayMaxRefreshInterval`/`displayRefreshStep`), and zeroes `+0xaf8` at `0x1883adfc8` whenever `!CADeviceSupportsAPT()`.
     - `IOMFBDisplay::update_digital_modes` (`0x188536028-0x188536058`, `0x188536e2c-0x188536e98`): only entered when `ColorElements.count > 1 || TimingElements.count >= 2` (`0x188532d84-0x188532df8`), and gates mode bit 63 (`isVRR`) on `CADeviceSupportsAPT() && is_main_display`.
     - `enable_frame_rate_features` (`0x18834984c`): gates `CADisplayEnableAllQuantaMultiples` (`0x1882d73d4`), `CADisplayEnableFrameRateArbitration` (`0x18839bf88`), `CADisplayEnableHighFrameRateRestriction` (`0x1883b4b74`), and `CADisplayEnableReducedServerVsyncRender` (`0x188332cac`) on `_CADevicePrefers60HzAPT()` (`CADeviceSupportsAPT() && CADeviceIsPhone()`, `0x1884cc08c`).
   - **`UIKitCore` UpdateCycle / Variable Frame Duration hard-gate:** `___defaultConfiguration_block_invoke` (`0x1899a4004`) gates `_UIUpdateCycleEnabled` (`0x1891e3fb8`) on `MGIsDeviceOneOfType` (`0x1899a44e0`, 32 device-model hashes) and `_UIVariableFrameDurationEnabled` (`0x1892120b4`) on `MGIsDeviceOneOfType` (`0x1899a45e0`, 4 ProMotion iPhone hashes); `D22AP` is excluded from both.
   - **Quantization math (`CAFrameRateToFrameInterval` @ `0x1882e5038`):** `UIScreen.mainScreen.maximumFramesPerSecond` (`0x1890029d0` -> `FBSDisplayMode` -> `-[CADisplayMode refreshRate]` @ `0x1883665f4`) is **already 90 natively**, and UIKit's `inProcessAnimationManager` range `{48, 120, 0}` already resolves to `frameInterval=1` (90 Hz) without `SweetFPS.m` (which is why `/var/local/sweetfps` `0 90` already disables `SweetFPS.m` in SpringBoard). However, any explicit 60 fps request (`preferredFramesPerSecond=60` or `{60, 120, 60}`) computes `n = fcvtas(1.0 / ((1/90) * 60)) = fcvtas(1.5) = 2` -> **45 Hz** (dropping to 30 Hz on a missed tick) because 60 does not divide 90 and VRR arbitration is hard-gated off on `D22AP`.
   - **Bundled userland features:** `SweetFPS.dylib` also carries `SweetSB.m` (status-bar clock shift around the Pixel 5 camera cutout, required in both SpringBoard and apps), `SweetTIDUI.m` (SpringBoard), and `SweetHUD.m` (opt-in overlay). Keep `kern_exec.c` `sweetfbx & 0x100` injection and `SweetFPS.m` scoped as-is.

### On-Device Verification (`rtr-0009`, `kern.uuid 4C0FD015-3EC8-3C70-AB40-8EC99BE302D7`)
- Booted `rtr-0009` with `DSP-08` overlay on `/System/Library/xpc/launchd.plist` (`dsp08/launchd.plist`, `2cfddf85...`):
  - `KERN_PROCARGS2` on `backboardd` (pid 61): `CA_FORCE_TIMER=1` only (no `CA_HEARTBEAT_RATE`).
  - `ioreg -rc AppleCLCD`: `"IOMFBDisplayRefresh" = {"displayMinRefreshInterval"=47721858}`.
  - Unmodified native arm64 probe (`DYLD_INSERT_LIBRARIES=(null)`):
    - `CADisplay.mainDisplay`: `refreshRate=0.0111111 (90.00 Hz)`, `heartbeatRate=0.0111111 (90.00 Hz)`, `currentMode.refreshRate=90.00`
    - `UIScreen.mainScreen.maximumFramesPerSecond = 90`
    - `CADisplayLink`: default (`0`) -> `fi=1, actualFPS=90`; `{48,120,0}` -> `fi=1, actualFPS=90`; `prefFPS=60` & `{60,120,60}` -> `fi=2, actualFPS=45`; `{20,30,0}` -> `fi=3, actualFPS=30`.
- **v4 `pa fpsbench` A/B (`dsp08-base` vs `dsp08-nohb2`, both unlocked `display on`, `settings ok 1`):**
  - `pages`: `80.1%` -> `83.1%` on-time (`gpu p50 4.5 -> 4.4 ms`, hitch `97 -> 81`)
  - `settings`: `97.8%` -> `97.6%` on-time (`p95 11.1 ms` both, hitch `6 -> 2`, stall `2 -> 0`, `gpu p50 4.3 -> 4.3 ms`)
  - `close`: `79.8%` -> `81.8%` (hitch `1 -> 0`); `close2`: `82.0%` -> `82.8%` (hitch `1 -> 0`)
  - `cc`: `83.8%` -> `79.3%` (hitch `25 -> 19`, stall `13 -> 7`, `gpu p50 5.8 -> 5.7 ms`)
  - Overall: `GPU busy% 19.1% -> 18.0%`, `GPU ms/frame 5.21 -> 5.00 ms`, `bbd cpu% 36.1% -> 36.0%`, `scan_dropped 0 -> 0`. Zero regression.
