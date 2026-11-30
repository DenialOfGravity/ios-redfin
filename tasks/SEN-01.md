# SEN-01: Auto-brightness

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SEN-01` (worktree `~/wt/SEN-01`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 3/5 |
| Estimate | 2-3 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | SEN-02, TEL-05 |
| Earlier work | in main (xnu/src): patch 1520 |
| Kernel changes | commits on `task/SEN-01` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-auto-brightness-parked-2026-11-15.md
- ctx patches 1306

## Where it stands (2026-11-26; verify on the phone before relying on it)
Parked on 11-15: the slider works; covering the sensor changes nothing. The light sensor reaches iOS, but the link to CoreBrightness was missing. Since then sensors moved into the kernel (1306).

## Goal
Auto-Brightness on: level follows ambient light like an iPhone.

## Steps
1. Find what CoreBrightness (backboardd) consumes on the iPhone X: an ALS HID service (AppleSPU 'als' usage, event type, lux/colour fields) and IOKit properties.
2. Make the kernel bridge publish exactly that service shape.
3. Test by covering/lighting the sensor (TCS3701 sits under the display: brightness feedback into the sensor may need compensation, as stock does; note it).

## Done when
Brightness follows ambient changes with Auto-Brightness on.

## Out of scope
True Tone (SEN-02).

## Result log

- 2026-11-29 19:09 migration: the report below moved here from agent/briefs/2026-11-26/results/SEN-01.md

### Report


- **Outcome**: done — Auto-Brightness now ramps the OLED panel smoothly at 60 Hz with ambient light and throttles ALS dispatch to CoreBrightness's requested `ReportInterval`. Promoted to new default (`rsen01c`) per owner request.
- **Root cause**:
  - `SweetHIDALS` (`1298`) and in-kernel `sweet_sensors.c` (`1306`) were already delivering live TCS3701 lux + CIE XYZ to CoreBrightness (`kAABStateAutoBrightness`).
  - However, `AppleARMBacklight` lacked `"new-backlight-architecture" = true` and `"backlight-marketing-table"` (`OSData`, 101 `uint32_t` 16.16 nits entries, `2.00..500.00` nits; required by `_DisplayCreateWithID` in `CoreBrightness` when `new-backlight-architecture` is true), so CoreBrightness stayed in its legacy `ambient/slope=0` path during live ramps and never updated the panel.
  - `AppleARMBacklight::setProperties()` also ignored `"brightness-nits"` (16.16 nits) writes, and `SweetHIDSensor::post()` dispatched unthrottled ~55 Hz ADSP `on_change` TCS3701 samples despite `ReportInterval = 400000` us.
- **Changes**:
  - Branch: `wq/SEN-01` (local only, based on `78d36c3391` / `rdef1127`)
  - Commit: `9343f280250b150d6f4990de2083ae4f291f1dab`
  - Bundle: `agent/stage/wq-SEN-01.bundle`
  - Patch: `xnu/patches/1520-redfin-auto-brightness-nits-and-als-rate.patch` (`bsd/dev/sweet_motion.c`, `iokit/Kernel/arm/SweetFramebuffer.cpp`, `iokit/Kernel/arm/hid/SweetHID.cpp`)
  - Sysctls (both default `1`, boot-args `sweetblnits` / `sweetalsthrottle`):
    - `kern.sweet_bl_nits=1`: publishes `new-backlight-architecture` + 101-entry 16.16 `backlight-marketing-table` (2..500 nits, mid ~155.3 nits) on `AppleARMBacklight` and maps `"brightness-nits"` (16.16) writes to panel DBV (`fFB->blSet` + `publish`).
    - `kern.sweet_als_throttle=1`: throttles real ADSP ALS dispatches to `ReportInterval` us while updating `fLastReal` and passing wake-repost/synthetic samples immediately.
  - Build: `builds/xnu/wq_SEN-01-9343f28025` (`ISA check ok`, `kernel.development.sweet` sha256 `21d3bdf592917bfcfc0a04405ac6769adc06692173a2aa311bf2d33cb1f33837`)
  - Image: `rsen01c/redfin-rsen01c.img` (base `rdef1127`, sha256 `8376b25fcf19007eebe225e58c9396ceff74ce1f4cf59239e78506d5bea394e8`, `kern.uuid` `84DF5F47-6493-3249-9DA7-D44B7CA69F47`)
  - Promotion (owner-directed): `agent/cycle-base.txt` -> `rsen01c` (backup `.pre-rsen01c`), `privr-pm:state/redfin.toml` updated (`rsen01c` + `MobileGestalt.plist`).
  - Phone files changed: `/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist` (sha256 `eb6298de721602b222f147982c1a7936a0c6fb550b8fe251976d02110426c69a`; added `CacheExtra["lo3szoQ4sLy7o3+ZD0GcAQ"] = true` for `ambient-light-sensor` so Settings -> Accessibility -> Display & Text Size shows the Auto-Brightness switch).
- **Verification**:
  - `pa cycle rsen01c builds/xnu/wq_SEN-01-9343f28025 rdef1127`: booted in 45 s, `panic 0`; `backboardd` read `new-backlight-architecture = true` and `backlight-marketing-table = <data 404 bytes>`.
  - Cold-boot ramp: `155.02 nits -> level 319` (`panel level 0x13f`) stepping smoothly at 60 Hz.
  - Live ambient ramp (`poke m fake als 1000 5500`): `ioreg` `value 139 (67 nits)` -> ramped up smoothly to peak `168.16 nits (level 346)` -> returned to `106.14 nits (level 220)` -> dimmed to `5.40 nits (level 15)` in 13-14 lux room.
  - ALS throttling: steady-state rate dropped 22x from ~54.8 Hz to 2.5 Hz (`ReportInterval = 400000` us), 0 events during `pa sleep`, 15 ms cached wake repost on `pa wake`.
  - `mg_test ambient-light-sensor lo3szoQ4sLy7o3+ZD0GcAQ 8Shl+AdVKo09f1Sldkb0kA`: all `true`.
  - Owner confirmed live auto-brightness, Settings Auto-Brightness switch, and status-bar signal bars working on phone.
- **Leftovers on the phone**: none (`m knob every` restored to `1000`, `rsen01c` is now the promoted default).
- **Open issues / Notes**:
  - Under-display TCS3701 OLED-to-sensor feedback: no oscillation observed at 13-14 lux (`5.4 nits` steady), but bright-screen-in-dark-room feedback should be watched in daily use (may benefit from panel-luminance subtraction if floor lifts on bright white UI in pitch dark).
  - `NEEDS GEMINI`: none.
  - `OWNER ACTION`: none (optional sanity checks shared in chat: manual slider override, dark-room bright-UI stability, sunlight/flashlight ramp, sleep/wake).
