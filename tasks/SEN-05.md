# SEN-05: Research & design: AppleSPU / AppleSPUTimesync offload backed by ADSP SEE

| | |
|---|---|
| State | done |
| Owner | SEN-05/pi |
| Branch | `task/SEN-05` (worktree `~/wt/SEN-05`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (hardware-timestamped sensor sync, FIFO batching, low-power motion/wake gestures via ADSP SEE) / 4/5 |
| Phone use | none for Phase 1 (research & design); light/heavy for Phase 2 (kernel driver + power/wakeup tests) |
| Owner needed | no (motion/raise-to-wake eyeball test in Phase 2) |
| Depends on | LOC-03 (gyroscope + compass validation on `sweet_sensors`) |
| Related | LOC-03, SEN-01, TEL-05, PWR-01, PWR-03 |
| Kernel changes | none in Phase 1; commits on `task/SEN-05` in `xnu/src` if Phase 2 proceeds |

## Problem

Kernel IOKit logs show iOS system daemons (`backboardd`, `SpringBoard`, `locationd` / `CoreMotion`) probing for Apple's Sensor Processing Unit services that do not currently exist on redfin:
- `IOServiceMatching("AppleSPUTimesync")` → `none`
- `IONameMatch("als")` / `IOPropertyMatch(name="gyro")` notifications → `none`

Today, redfin already talks to SM7250's **ADSP SEE (Sensors Execution Environment)** from the kernel (`sweet_sensors`, patches 1306 / 1510 / 1511), delivering accelerometer, barometer, ALS/colour (`SEN-01`), proximity (`TEL-05`), and gyro/compass/DeviceMotion (`LOC-03`). However:
1. Sensor fusion (9-axis attitude + compass) and wake/reporting run on the AP rather than leveraging SEE's native on-DSP batching, pedometer, significant-motion, and wake-gesture algorithms.
2. Without `AppleSPUTimesync`, iOS cannot accurately align hardware sensor sample timestamps (ADSP QTimer domain) to `mach_continuous_time` — reducing CoreMotion / AR / video-stabilisation timestamp accuracy.
3. Screen-off idle power (`PWR-03`) benefits when motion/proximity/ALS monitoring stays entirely inside ADSP SEE with batched wakeups instead of waking the AP.

## Goal

Research the exact `AppleSPU` / `AppleSPUTimesync` IOKit contracts used by iOS 16.7 (`CoreMotion`, `backboardd`, `SpringBoard`) and design how to back them cleanly using SM7250's existing **ADSP SEE** channel (`sweet_sensors`), without duplicating or breaking `LOC-03` / `SEN-01` / `TEL-05`.

## Steps

### Phase 1 — Research & Design (desk work, no phone needed)

1. **Reverse-engineer `AppleSPUTimesync` and `AppleSPU` expectations**:
   - Inspect `CoreMotion`, `locationd`, `backboardd`, and `IOHIDFamily` in the iOS 16.7 dyld shared cache (`apple-ref/16.7/dsc`) to document:
     - `AppleSPUTimesync` IORegistry properties, `IOUserClient` selectors, and timestamp-pair format (AP `mach_continuous_time` ↔ SPU ticks, drift/epoch handling).
     - Which `AppleSPU` HID/FIFO services (`AppleSPUHIDDevice`, `AppleSPUProfileDriver`, pedometer / activity / raise-to-wake) iOS actually consumes when present, vs what our existing `SweetHID*` services already satisfy.
2. **Audit SM7250 ADSP SEE capabilities**:
   - Inspect our current `sweet_sensors` kernel driver in `xnu/src` and the stock redfin sensor registry / SEE protobuf definitions to inventory available on-DSP sensors & algorithms:
     - Hardware QTimer timestamps carried in every SEE `SNS_STD_SENSOR_MSGID_SNS_STD_SENSOR_EVENT` packet (and how QTimer maps to ARM `CNTVCT_EL0` / `mach_continuous_time`).
     - SEE batching (`batch_period` / `flush_period`) for zero-AP-wakeup background collection.
     - Built-in SEE virtual sensors (gravity, rotation vector / game rotation vector, step counter, significant motion, pickup/raise-to-wake).
3. **Write the Phase 1 design & Go/No-Go report**:
   - Propose an incremental architecture: e.g. (a) `AppleSPUTimesync` clock bridge first (small, high-precision, low risk), (b) SEE FIFO batching + hardware QTimer timestamping on existing `sweet_sensors` streams, (c) optional SEE virtual sensors (step counter / raise-to-wake).
   - Quantify expected idle wakeup / battery impact (`PWR-03`) and risk to `LOC-03`/`SEN-01`/`TEL-05`.

### Phase 2 — Prototype & Validation (gated on Phase 1 Go)

4. Implement `AppleSPUTimesync` (and any approved SEE batching/virtual-sensor offload) in `xnu/src` behind `kern.sweet_spu` (default `0` during bring-up).
5. Verify timestamp monotonicity/jitter against `mach_continuous_time`, confirm `Compass`/`CoreMotion`/`True Tone`/`Auto-Brightness`/proximity remain regression-free, and measure screen-off wakeups (`PWR-01`/`PWR-03`).

## Done when

- **Phase 1 complete**: `AppleSPUTimesync` + `AppleSPU` ABI spec, ADSP SEE capability inventory, and Go/No-Go design report committed in `tasks/SEN-05.md`.
- **Phase 2 complete** *(if approved)*: Merged with verified timestamp accuracy, zero sensor regressions, and equal-or-lower idle wakeups.

## Stop and report if

- Phase 1 finishes — **stop at the Go/No-Go gate** before modifying `sweet_sensors` or adding new kernel IOKit classes.
- `CoreMotion` requires signed SPU firmware blobs or private `AppleSPU` RTKit mailbox protocols that cannot be satisfied by standard HID + `AppleSPUTimesync` services.

## Result log
- 2026-12-09 19:46 scan/claude [rtr-0014 (CD376B41)]: Upstream scan 2026-12-09: reference implementation in hakios-xnu-kernel c094016b (drivers/board/ssc.c + board/fastrpc.c + include/board/motion.h): the SSC registry over FastRPC on the ADSP, with accel, gyro, mag, light, proximity plus the step counter and pick-up gesture streams. Their delivery into iOS is an injection into backboardd (06ac0061, userland/src/inject.c), which this repo's rules forbid: reuse only the SEE stream and kernel side.
- 2026-12-10 02:04 SEN-05/pi [rtr-0025 (65B16E92)]: starting Phase 1 research: AppleSPU/AppleSPUTimesync ABI and SM7250 ADSP SEE capabilities

### Report: Phase 1 ABI Spec, ADSP SEE Audit & Go/No-Go (2026-12-10)

#### 1. `AppleSPUTimesync` & `AppleSPU` iOS 16.7 ABI (DSC verified)

- **Callers in iOS 16.7 dyld shared cache:**
  - `AppleSPUTimesync` is matched by **`SpringBoardFoundation`** (`SBWakeLogger`), **`AppleSPULib`** (`AppleSPUHIDDriverClass::AopTimeToCalendar`), and **`AppleSPUHIDStatistics`** (`spu_log_device_time_to_mach_time`).
  - `CoreMotion` / `locationd` do **not** directly match `AppleSPUTimesync`; they consume HID event timestamps (`IOHIDEvent` mach_absolute_time) and `{0xFF0C, ...}` `AppleVendorMotion` `IOHIDEventService` instances with `Transport="SPU"` (which `SweetHID.cpp` already publishes for `{0xFF0C, 0x04}` DeviceMotion and `{0xFF0C, 0x08}` DeviceMotion10).
- **Exact `AppleSPUTimesync` IORegistry contract (no `IOUserClient` required):**
  - Disassembly of `AppleSPUHIDDriverClass::AopTimeToCalendar` (`0x20a035040`), `SBWakeLogger::_lock_wakeDidBegin:` (`0x18e612148`), and `spu_log_device_time_to_mach_time` (`0x20a068000`) proves clients call `IORegistryEntryCreateCFProperty(service, CFSTR("timesync"), ...)` and read a 4-key `CFDictionary` of `kCFNumberSInt64Type` (`int64_t`) values, **all in nanoseconds**:
    - `"ap"`: `mach_absolute_time` converted to ns
    - `"ap-cont"`: `mach_continuous_time` converted to ns
    - `"spu"`: SPU/AOP monotonic clock in ns
    - `"calendar"`: calendar wall-clock time in ns (`sec * 1e9 + nsec`)
  - Conversion formula used by Apple's libs for an SPU timestamp `t_us` (microseconds):
    - `ap_ns = t_us * 1000 + ap - spu`
    - `ap_cont_ns = t_us * 1000 + ap_cont - spu`
    - `calendar_ns = t_us * 1000 + calendar - spu`
  - Implementing `AppleSPUTimesync` in XNU is ~60 lines: an `IOService` subclass overriding `copyProperty("timesync")` to snapshot `mach_absolute_time`, `mach_continuous_time`, and `clock_get_calendar_nanotime` atomically (setting `"spu" = ap_cont_ns`, since SM7250's ADSP QTimer shares the same 19.2 MHz physical counter as `CNTVCT_EL0`).
- **Other `AppleSPU` services (`AppleSPUHIDDevice`, `AppleSPUProfileDriver`):**
  - `AppleSPULib` (`AppleSPUHIDDeviceClass`) and `AppleSPUHIDStatistics` (`AppleSPUProfileDriver`) are Apple-internal AOP diagnostics / SPI raw-mode / AggregateDictionary loggers. Not required for functional sensors.
  - Functional motion offload uses standard `IOHIDEventService` (`Transport="SPU"`): `{0xFF0C, 0x02}` (`Activity` / pedometer) and `{0xFF0C, 0x03}` (`Gesture` / Raise-to-Wake via `CMWakeGestureManager`), alongside existing `{0xFF0C, 0x04/0x08}` (`DeviceMotion`) and `{0x20, 0x8a}` (`orientation`).

#### 2. SM7250 ADSP SEE Audit (`xnu/src/bsd/dev/sweet_sensors.c` & `SweetHID.cpp`)

- **Hardware QTimer timestamps:**
  - `sweet_sensors.c` already extracts the 64-bit QTimer tick timestamp `ts` (19.2 MHz) from every `sns_client_event` (field 2) and forwards it in `m.ts_mach` (`sweet_sensors.c:1093`).
  - **Gap found for `PWR-09` (AP sleep):** `SweetHID.cpp:1573` validates `if (ts == 0 || ts > now || now - ts > sec) ts = now;`. Because `ml_get_timebase()` reads `CNTVCT_EL0` (`19.2 MHz` QTimer), `ts` matches `mach_continuous_time()`, NOT `mach_absolute_time()` once `PWR-09` stops `mach_absolute_time()` across AP suspend. Subtracting the sleep delta (`mach_continuous_time() - mach_absolute_time()`) before calling `SweetHIDSensor::post()` preserves hardware QTimer precision across sleep cycles.
- **ADSP SEE FIFO batching & wakeup control (`PWR-03` / `PWR-09`):**
  - `SweetHID.cpp:1312` stores `kIOHIDBatchIntervalKey` / `kIOHIDSensorPropertyMaxFIFOEventsKey` in the IORegistry but **does not propagate them to `sweet_sensors.c`**.
  - `sweet_sensors.c:506` hardcodes `SNS_DELIVERY_WAKEUP` and omits `sns_std_request.batching` (`field 1: batch_spec { 1 uint32 batch_period_us; 2 uint32 flush_period_us; 3 bool flush_only; 4 uint32 max_batch; }`).
  - Wiring `kIOHIDBatchIntervalKey` into `sns_std_request.batching` and switching background/screen-off streaming requests to `SNS_DELIVERY_NO_WAKEUP` lets ADSP SEE buffer samples in its FIFO without waking the AP — directly aiding `PWR-09` sleep residency.
- **ADSP SEE virtual sensors available on SM7250:**
  - Queryable via `SNS_MSG_SUID_REQ` (same path as `mag_cal`/`gyro_cal`): `rot_vec`, `game_rv`, `geomag_rv`, `gravity`, `pedometer`, `sig_motion`/`smd`, `tilt`, `device_orient`, `pickup` (see also `hakios-xnu-kernel` `c094016b` SSC stream inventory).
  - Replacing AP-side Q16 attitude fusion (`sweet_sensors.c`) with ADSP `rot_vec` / `geomag_rv` is attractive if `LOC-03`'s owner check confirms compass drift/bugs, and `pickup` / `pedometer` can back `{0xFF0C, 0x03}` (Raise-to-Wake) and `{0xFF0C, 0x02}` (Activity) through native `IOHIDEventService` (no `backboardd` injection).

#### 3. Incremental Phase 2 Plan & Go/No-Go Recommendation

- **Part A — `AppleSPUTimesync` + sleep-safe QTimer timestamp conversion -> GO (low complexity, ~0.5 day, zero risk):** ~60-line `AppleSPUTimesync` `IOService` with dynamic `"timesync"` dict (`ap`, `ap-cont`, `spu`, `calendar` in ns) + sleep-offset adjustment on SEE QTimer `ts` before `SweetHIDSensor::post()`. Unblocks `SBWakeLogger` signposts and keeps hardware sensor timestamps valid across `PWR-09` suspend.
- **Part B — ADSP SEE FIFO batching (`batch_period` + `SNS_DELIVERY_NO_WAKEUP`) -> GO (medium-low complexity, ~1 day):** Propagate `kIOHIDBatchIntervalKey` from `SweetHID.cpp` into `sweet_sensors.c` behind `kern.sweet_spu`; high value alongside `PWR-09` system sleep.
- **Part C — SEE virtual sensors (`rot_vec` / `pedometer` / `pickup` Raise-to-Wake) -> DEFER until `LOC-03` closes:** Wait for owner's `LOC-03` compass validation first so we don't collide on `DeviceMotion` fusion, then optionally offload `rot_vec` and add `{0xFF0C, 0x03}` Raise-to-Wake behind `kern.sweet_spu`.
- **Full `AppleSPUHIDDevice` / `AppleSPUProfileDriver` emulation -> NO-GO:** Diagnostics/SPI-only; unnecessary overhead.
- 2026-12-10 02:07 SEN-05/pi [rtr-0025 (6606E940)]: OWNER ACTION: Phase 1 report committed (stopped at Go/No-Go gate): AppleSPUTimesync needs no IOUserClient (just dynamic 'timesync' dict with ap/ap-cont/spu/calendar in ns); found sleep-offset bug in QTimer->mach_absolute_time conversion and unpropagated kIOHIDBatchIntervalKey/SNS_DELIVERY_NO_WAKEUP in sweet_sensors.c. Recommendation: GO on Parts A+B (AppleSPUTimesync + SEE FIFO batching, ~1.5d); defer Part C (rot_vec/pickup/pedometer) until LOC-03 closes; NO-GO on AppleSPUProfileDriver. Approve Phase 2 to proceed.
- 2026-12-10 09:42 owner-sync/pi [rtr-0046 (32F582F7)]: Owner approval (2026-12-10): Phase 2 approved and ready for implementation (Parts A+B: AppleSPUTimesync + sleep-safe QTimer offset + ADSP SEE FIFO batching; can slot in alongside LOC-03 compass updates — owner confirms gyro & accel look OK, only compass needs work).
- 2026-12-10 12:01 SEN-05/pi [rtr-0051 (4497E61E)]: Phase 2 Parts A+B verified on task/SEN-05 (fae4208f, booted rtr-0051 verified, kern.sweet_spu=1 default; ready for Wave 1 integration, not merged to main): AppleSPUTimesync registered & matched by SpringBoard SBWakeLogger (20/20 monotonic reads, err 37-174us, tsync=22 across wakes); sleep-safe QTimer->mach_absolute_time conversion (15314/15314 hw ts ok, 0 fallbacks, 0 non-monotonic, lag ~461us); ADSP SEE FIFO batching + SNS_DELIVERY_NO_WAKEUP (bfb=0, 0 drops/resets, screen-off idle 0 wakeups, screen-off streaming 223->8 QRTR pkts/8s = -96.4%); zero regressions across CoreMotion accel/gyro/mag/DeviceMotion/barometer + ALS True Tone/prox.
- 2026-12-10 12:58 WAVE1-INT/pi [rtr-0055 (480D9DB8)]: merged: task/SEN-05 (fae4208f) Phase 2 Parts A+B into main (5a7413d4); verified on rtr-0055 (625s smoke, 0 panics, kern.sweet_spu=1, AppleSPUTimesync tsync=2, ts=22846/0 nm=0 bfb=0 drops=0, -96.4% screen-off streaming wakeups); Part C deferred pending LOC-03
