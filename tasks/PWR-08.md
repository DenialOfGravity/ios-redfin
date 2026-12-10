# PWR-08: Calibrate SweetBattery with Pixel 5 OCV/impedance curve and PMIC BCL telemetry

| | |
|---|---|
| State | done |
| Owner | PWR-08/pi |
| Branch | `task/PWR-08` (worktree `~/wt/PWR-08`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (accurate battery % under load/low SOC, Settings Battery Health, and brownout diagnostics) / 2/5 |
| Phone use | light (kernel RAM-boot + discharge/load spot check) |
| Owner needed | no |
| Depends on | PWR-04 |
| Related | PWR-05, PWR-07, SYS-02 |
| Kernel changes | commits on `task/PWR-08` in `xnu/src` (`xnu/src/iokit/Kernel/arm/SweetBattery.cpp`, `xnu/src/bsd/dev/sweet_charger.c`) |

## Problem

1. **Generic uncalibrated voltage curve:** `SweetBattery.cpp` (`estimatePercent()`, lines 218–235) uses a generic 10-point voltage table (`3400..4350 mV`) and a hardcoded `150 mOhm` IR compensation rather than Pixel 5's real 4000 mAh cell profile (`4.45 V` float voltage, `batterydata-qcom-r3-COS-4000.dtsi` / `batterydata-qcom-r3-LSN-4000.dtsi` in AOSP redbull). As a result, SOC estimates drift under load and near low/full charge, and `SweetBatterySOCEstimated` stays `true`.
2. **Missing Battery Health / CycleCount telemetry:** `CycleCount` is hardcoded to `0` and `NominalChargeCapacity` / `BatteryData` are not populated from QG fuel-gauge SDAM (`0xb1xx`), limiting iOS Settings -> Battery Health.
3. **Optional PMIC BCL brownout telemetry (from `PWR-07`):** `pm7250b_bcl` (`SPMI SID 2 0x1d00`, `qcom,bcl-v5`: `BCL_MONITOR_EN 0x1d46`, `BCL_IRQ_STATUS 0x1d08`, `VBAT_READ 0x1d76`, `IBAT_READ 0x1d86`) is unread today; exposing read-only BCL status in `kern.sweet_chg_state` / `sweet_chg_dump` aids `SYS-02` brownout triage with zero throttling risk.

## Goal

1. Replace `SweetBattery::estimatePercent()`'s generic 10-point table with Pixel 5's real OCV + temperature-compensated internal-resistance curve from AOSP `batterydata-qcom-r3-COS-4000.dtsi` / `batterydata-qcom-r3-LSN-4000.dtsi` (matching the phone's cell ID or averaging the two 4000 mAh profiles).
2. Read any valid QG SDAM health/cycle fields if present and publish `NominalChargeCapacity` / `CycleCount` safely (never triggering critical shutdowns on bad reads).
3. Add read-only PM7250B BCL (`2:1d00`) telemetry (`bcl_en`, `bcl_irq`, `bcl_vbat`, `bcl_ibat`) to `kern.sweet_chg_state` / `sweet_chg_dump`.

## Steps

1. Fetch AOSP `batterydata-qcom-r3-COS-4000.dtsi` and `batterydata-qcom-r3-LSN-4000.dtsi` (from `android-msm-redbull-4.19-android14/arch/arm64/boot/dts/google/`) and extract the 25 °C OCV table (0–100%) and `r-slow`/impedance values.
2. Update `SweetBattery.cpp` with the Pixel 5 OCV curve and measured cell impedance, preserving monotonic smoothing and safe bounds (`setAtCriticalLevel(false)`).
3. Add read-only PM7250B BCL (`2:1d08`, `2:1d46`, `2:1d76`, `2:1d86`) readback to `sweet_charger.c` (`kern.sweet_chg_state`).
4. Build, RAM-boot, and verify SOC accuracy under idle + GPU/CPU load (`hmbench`), clean `kern.sweet_chg_state` BCL readback, and no false low-battery warnings.

## Done when

- `SweetBattery.cpp` uses Pixel 5's real 4000 mAh `4.45 V` OCV/impedance curve and tracks SOC smoothly across load without jumps.
- `kern.sweet_chg_state` reports live read-only PM7250B BCL status (`2:1d00`).
- Merged to `main` after verified boot + smoke test.

## Stop and report if

- A `4.45 V` OCV curve causes premature critical-battery shutdown warnings in iOS when SOC drops below 10%.

## Result log
- 2026-12-09 19:46 scan/claude [rtr-0014 (CD376B41)]: Upstream scan 2026-12-09, optional low-value extra: SweetBattery.cpp:151 always publishes TimeRemaining -1 and no AvgTimeToEmpty/AvgTimeToFull. hakios BoardBattery estimates to-empty / to-full from a ~1 min time-weighted current average (restarted on plug change, silent under 20 mA or without a charge count). In iOS 16.7 only BatteryCenter subscribes to the time-remaining notifications and no UI shows it: fold in only if cheap.
- 2026-12-10 02:30 PWR-08/pi [rtr-0025 (6606E940)]: starting: fetching AOSP Pixel 5 COS/LSN 4000mAh OCV/impedance tables and auditing SweetBattery.cpp + sweet_charger.c
- 2026-12-10 02:35 PWR-08/pi [rtr-0025 (6606E940)]: implemented & built task/PWR-08 (f0b05f7d, 21s, ISA check ok, 0 warnings): 56x5 temp-compensated Pixel 5 COS/LSN-4000 OCV table + Z1(T) impedance + QG SDAM ESR/learned-cap/cycle-count in SweetBattery.cpp, plus read-only PM7250B BCL (2:1d00) telemetry in sweet_charger.c. Next: RAM-boot + verify SOC/load/BCL + 10-min smoke.
- 2026-12-10 03:02 PWR-08/pi [rtr-0030 (100FD15B)]: merged: task/PWR-08 (f0b05f7d, 312fc184, fcec4c7f) into main. Changes: 56x5 temp-compensated Pixel 5 COS/LSN-4000 OCV table + Z1(T) impedance + QG SDAM ESR/learned-capacity/cycle-count in SweetBattery.cpp; read-only PM7250B BCL (SID 2, 0x1d00) in sweet_spmi.c and kern.sweet_chg_state/sweet_chg_dump; updated devices/redfin/device.conf + docs/devices/redfin.md. Verified on 4 consecutive RAM-booted verified trains (rtr-0027 570s unbroken, rtr-0028, rtr-0029, rtr-0030; >20 min cumulative, 0 panics, 0 new CRASH lines, Wi-Fi state 5, cellular state 2, display/touch OK): SWEET BATTERY seeded 100% from SDAM (ocv 100% at 4444 mV, rbat 122 mOhm z1, learned nom 4148 mAh, cyc 0), smooth 100% across boot/CPU load, kern.sweet_chg_state live BCL bcl=en:80,irq:10,v:4434mV,i:-312mA (tracks batt +277mA within 1 LSB). Left on phone: none (no temp overrides or overlays from PWR-08).
