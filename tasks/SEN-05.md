# SEN-05: Research & design: AppleSPU / AppleSPUTimesync offload backed by ADSP SEE

| | |
|---|---|
| State | doing |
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
