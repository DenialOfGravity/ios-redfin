# LOC-03: Gyroscope and compass

| | |
|---|---|
| State | blocked |
| Owner | unassigned |
| Branch | `task/LOC-03` (worktree `~/wt/LOC-03`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 3/5 |
| Estimate | 1-3 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | TEL-05, SEN-01 (same bridge) |
| Earlier work | in main (xnu/src): patch 1510, 1511 |
| Kernel changes | commits on `task/LOC-03` in `xnu/src` |

## Read
- claude/redfin-inventory-2026-11-16.md (Sensors)
- ctx patches 1306

## Where it stands (2026-11-26; verify on the phone before relying on it)
Accelerometer works. Gyro and compass were 'unclear, likely not working' on 11-16, before the sensor bridge moved into the kernel (1306: kern.sweet_sensors_ready = 6, meaning unknown: check).

## Goal
Gyro and magnetometer data reach iOS like an iPhone X: Compass app works (with calibration), device-motion (attitude) works in apps.

## Steps
1. Check what sweet_sensors exposes (ready=6: which sensors?) and whether iOS has the gyro/compass services (ioreg / locationd / CoreMotion oslog).
2. Open Compass and Level (Measure app) and watch CoreMotion logs.
3. Add the missing sensor streams from the ADSP SEE (gyro: lsm6dsr on redfin, mag: check stock registry) with iPhone X-style units/orientation; batch at sane rates (the wake doc says the sensor stream is already ~100 Hz with display on: don't make wakeups worse).

## Done when
Compass shows a heading that follows rotation; motion attitude in an app.

## Result log

- 2026-11-28 20:53 migration: the report below moved here from agent/briefs/2026-11-26/results/LOC-03.md; state blocked: implemented and verified stationary; waiting for the owner's rotation/tilt check

### Report


- **Outcome**: partial (implemented & stationary-verified; awaiting owner physical rotation/tilt check) — enabled `deg/s` gyro output + ADSP SEE `mag_cal`/`gyro_cal` streams (`1510`), registered Apple `{0xFF0C, 0x04}` and `{0xFF0C, 0x08}` DeviceMotion HID services (`1511`) fed by integer 9-axis gyro-integrated NWU attitude + 3D sphere-fit compass fusion, and verified `Compass.app` receives live `CMDeviceMotion` reports with `0` idle wakeups.

#### Changes
- **Branch**: `wq/LOC-03` (local only, base `78d36c33` / `rdef1127`), commits `92e954e4` (`1510`), `4c1709cd` (`1511`)
- **Bundle**: `PF/agent/stage/wq-LOC-03.bundle`
- **Kernel patches**:
  - `xnu/patches/1510-redfin-gyro-deg-and-cal-streams.patch`:
    - `kern.sweet_gyro_deg` (RW, default `1`): convert `lsm6dsr` gyro from `rad/s` to `deg/s` (`* 57.29578`) for CoreMotion `[CLGyro]`.
    - `kern.sweet_sensors_cal` (RW, default `3`): subscribe to ADSP SEE `mag_cal` / `gyro_cal` streams when compass / gyro are active and subtract integer-milli bias before posting HID reports.
  - `xnu/patches/1511-redfin-devicemotion-hid.patch`:
    - `iokit/Kernel/arm/hid/SweetHID.cpp` + `SweetMotion.h` + `KernelConfigTables.cpp`: register `SweetHIDDeviceMotion` (`{0xFF0C, 0x04}`) and `SweetHIDDeviceMotion10` (`{0xFF0C, 0x08}`) `IOHIDEventService` instances with `Transport="SPU"` and demand-driven `sweet_sensors_wake()` on open/close/`ReportInterval`.
    - `bsd/dev/sweet_sensors.c`: synthesize 88-byte `report_id=2` DeviceMotion reports (Q16 gyro-integrated NWU attitude quaternion `R_world_from_device`, tilt-compensated heading, online 3D sphere-fit hard-iron bias with `20 µT` horizontal cold-start seed, `LIS2MDL` Z-axis flip) only while `{0xFF0C, 4/8}` has an open client (`0` idle wakeups when closed).
    - `kern.sweet_sensors_devmotion` (RW, default `1`; write `2` to reset mag fit) and `kern.sweet_mag_zflip` (RW, default `1`).

#### Verification
- **Build & boot (`rloc03h`)**: `builds/xnu/wq_LOC-03-4c1709cda8/kernel.development.sweet.gz` (`ISA check ok`, RAM-boot `cycle result ok`, `panic 0`, `drops 0 resets 0`).
- **Idle power (`uptime 720 s` before opening Compass)**: `kern.sweet_sensors_stats`: `accel=off:72 gyro=off:0 als=off:146 prox=off:0 compass=off:0 pressure=off:0 | zf=1 dm=1:0` (`0` wakeups from gyro/compass/DeviceMotion; CPU `1.8%`).
- **Live `Compass.app` (`CLSensorFusionService` + `CMDeviceMotion` oslog)**:
  - `Compass` opened `{0xFF0C, 4}` (`mode,2,status,0x100,level,2`), receiving 50 Hz `CMDeviceMotion` reports (`QuaternionX -0.007001 QuaternionY 0.002000 QuaternionZ -0.704081 QuaternionW 0.710082`, `Heading 0.00`, `MagneticFieldAccuracy 1`).
  - Stationary sensor noise: accel `(-6, 15, -999) mg`, gyro `< 0.23 deg/s`, `LIS2MDL` mag `(141.4, -56.7, -131.7) µT` (`~0.4 µT` noise), `0°` cold-start heading drift. Closing `Compass` turned `gyro=off` and `compass=off` immediately.

#### Leftovers on the phone
- RAM-booted kernel `rloc03h` (`wq/LOC-03` @ `4c1709cd`); reverts cleanly on reboot to `rdef1127`.

#### Open issues / Next steps
- **OWNER ACTION**: When back at the phone, boot `builds/xnu/wq_LOC-03-4c1709cda8` (if rebooted), open **Compass**, check that the level crosshair moves naturally when tilting up/down/left/right without swinging heading, then rotate flat 360° (plus one slow figure-8 away from desk magnets) to confirm smooth dial rotation and North tracking.
- **NEEDS GEMINI**: none.
- 2026-12-08 17:36 LOC-03/mcp [rsv05c (68A93C14)]: Owner update: assessment ongoing — gyro might be fine, but compass is still a little buggy (TBC).
- 2026-12-10 09:42 owner-sync/pi [rtr-0046 (32F582F7)]: Owner update (2026-12-10): gyro and accelerometer look OK; only compass still needs work.
