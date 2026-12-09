# PWR-07: Research & design: ApplePPM Peak Power Manager backed by SM7250 PMIC BCL

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/PWR-07` (worktree `~/wt/PWR-07`) |
| Priority | tier 4 of 4 |
| Value / complexity | 2/5 (battery peak-current protection and clean `thermalmonitord`/`powerd` integration) / 3/5 |
| Phone use | none for Phase 1 (research & DT/ABI inspection); light for Phase 2 (PMIC BCL readback + load tests) |
| Owner needed | no |
| Depends on | nothing (`PWR-04` helpful for charger/PM7250B coordination) |
| Related | PWR-02, PWR-03, PWR-04, SYS-02 |
| Kernel changes | none in Phase 1; commits on `task/PWR-07` in `xnu/src` if Phase 2 proceeds |

## Problem

Kernel IOKit logs show `ApplePPM` (Apple's Peak Power Manager) failing to match (`IOServiceMatching("ApplePPM") -> none`). On iOS, `thermalmonitord`, `powerd`, and battery health subsystems use `ApplePPM` to coordinate dynamic peak-current budgeting across CPU, GPU, modem, and camera flash when battery voltage sags or SOC/temperature is low — preventing sudden brownout resets on aged cells.

On redfin today:
- Thermal capping works via `TSENS`, and `SweetBattery.cpp` polls `PM7250B` (SID 2, QG fuel gauge `0x4800`, charger `0x1000`, JEITA temperature zone `0x100d`) every 5 s over SPMI.
- Without `ApplePPM` (or Qualcomm's hardware BCL — Battery Current Limit — wired up), peak-current mitigation relies purely on thermal caps and ABL's boot-time PMIC defaults; iOS receives no peak-power budget telemetry or brownout mitigation notifications.

## Goal

Research what iOS 16.7 (`thermalmonitord`, `powerd`, `BatteryHealth`) actually expects from `ApplePPM`, inspect SM7250's **PMIC BCL** (`PM7250B` / `PM7250` `bcl-pmic5` peripheral + LMh hardware throttling) in the redfin device tree, and determine whether implementing a lightweight `ApplePPM` IOKit service backed by PMIC BCL telemetry is beneficial and safe (especially whether BCL trips are relevant to `SYS-02` spontaneous resets).

## Steps

### Phase 1 — Research & Design (desk work, no phone needed)

1. **Reverse-engineer `ApplePPM` callers & ABI**:
   - Inspect `thermalmonitord`, `powerd`, and `IOPM` clients in the iOS 16.7 dyld shared cache (`apple-ref/16.7/dsc`) to document:
     - `ApplePPM` IORegistry properties, `IOUserClient` selectors, and budget/mitigation notifications.
     - Whether missing `ApplePPM` causes any wasted polling/retry loops or degraded Battery Health reporting in Settings, vs silently falling back to thermal-only control.
2. **Inspect SM7250 PMIC BCL & LMh configuration**:
   - Check the stock redfin device tree for `qcom,bcl-v5` / `pm7250b_bcl` / `pm7250_bcl` SPMI addresses, VBAT/IBAT thresholds, and hardware LMh (Limits Management hardware) bindings.
   - Check whether ABL leaves PMIC BCL hardware protection already armed (and whether reading BCL status/last-trip registers over `sweet_spmi_read` can also help diagnose brownouts for `SYS-02`).
3. **Write the Phase 1 design & Go/No-Go report**:
   - Distinguish between:
     - **Minimal value**: exposing read-only PMIC BCL VBAT/IBAT alarms + safe peak-current caps in kernel (`SweetBattery` / `ApplePPM` stub) without accidentally throttling normal 90 Hz UI workloads.
     - **Full `ApplePPM` dynamic budgeting**: whether the complexity is justified on a healthy Pixel 5 cell.

### Phase 2 — Prototype & Validation (gated on Phase 1 Go)

4. Implement `ApplePPM` (or BCL telemetry + budget interface) in `xnu/src` behind `kern.sweet_ppm` (default `0` during bring-up), sharing SPMI access safely with `SweetBattery.cpp` and `SEN-04`.
5. Verify under combined CPU + GPU (`hmbench`) + flash/modem load that BCL thresholds report accurately, `thermalmonitord` stays clean, and normal UI `v4` bench / gaming performance is never falsely throttled.

## Done when

- **Phase 1 complete**: `ApplePPM` ABI audit, SM7250 PMIC BCL register/DT inventory, and Go/No-Go report committed to `tasks/PWR-07.md`.
- **Phase 2 complete** *(if approved)*: Merged with verified BCL readback, zero false throttling on `v4` bench, and clean `thermalmonitord` behaviour.

## Stop and report if

- Phase 1 finishes — **stop at the Go/No-Go gate** before writing kernel code.
- Enabling `ApplePPM` causes `thermalmonitord` to aggressively clamp CPU/GPU frequencies due to uncalibrated Pixel 5 battery impedance/health parameters (`SweetBattery` SOC is still an uncalibrated estimate).

## Result log

- **2026-12-09 (Phase 1 research & Go/No-Go report complete; stopped at Go/No-Go gate before kernel code):**
  - **iOS 16.7 `ApplePPM` caller audit (live `rsys10b-cold` klog + `pa oslog thermalmonitord`):**
    - Only **`backboardd`** (1x at `t = 49.566 s`) and **`CommCenter`** (2x at `t = 50.240 s`, `50.290 s`) call `IOServiceMatching("ApplePPM")`.
    - **`thermalmonitord` does NOT match or poll `ApplePPM`** (0 `ApplePPM` messages in `oslog`; its only errors are missing Apple-only thermal sensors like `PMGR SOC Die Temp Sensor3`, `PMU tdev5`, `TG0B`).
    - Zero retries, zero wakeups, and zero crashes from missing `ApplePPM` after boot — both `backboardd` and `CommCenter` silently fall back.
  - **SM7250 PMIC BCL hardware inventory (AOSP `pm7250b.dtsi` + `lito-redbull-thermal.dtsi` + `bcl_pmic5.c`):**
    - Peripheral: **`pm7250b_bcl: bcl@1d00`** on **SPMI SID 2 `0x1d00`** (`compatible = "qcom,bcl-v5"`).
    - Key registers: `0x1d46` (`BCL_MONITOR_EN`), `0x1d08` (`BCL_IRQ_STATUS`, bits 0..2 = L0/L1/L2), `0x1d48/49/4a` (`VBAT_ADC_LOW` / `COMP_LOW` / `COMP_TLOW`), `0x1d4b/4c` (`IBAT_HIGH` / `TOO_HIGH`), `0x1d76` (`VBAT_READ`), `0x1d86` (`IBAT_READ`).
    - Pixel 5 stock thresholds (`lito-redbull-thermal.dtsi`): `vbat_lvl0 = 3200 mV`, `vbat_lvl1 = 3100 mV`, `vbat_lvl2 = 3000 mV` (hysteresis 200 mV); `ibat_lvl0 = 5500 mA`, `ibat_lvl1 = 6000 mA` (hysteresis 200 mA); `bcl_soc` trip at 10% SOC.
  - **Go/No-Go recommendation:**
    - **Full `ApplePPM` IOKit service / dynamic budgeting -> NO-GO:** Zero runtime benefit (no polling/crash penalty when absent) and high risk of false CPU/GPU/modem throttling because `SweetBattery` SOC/impedance is uncalibrated. Hardware PMIC UVLO/BCL protection operates independently of `ApplePPM`.
    - **Optional minimal read-only BCL telemetry -> LOW-COST OPTIONAL:** If needed for `SYS-02` brownout triage, reading `2:1d08`/`1d46`/`1d76`/`1d86` in `kern.sweet_chg_state` or `sweet_chg_dump` is ~10 lines of read-only SPMI code with zero throttling risk.
- 2026-12-09 11:41 PWR-07/gemini [rsys10b-cold (4CDD48C0)]: Phase 1 research & Go/No-Go complete (stopped at gate): ApplePPM is only looked up at boot by backboardd (1x) and CommCenter (2x) with 0 retries/crashes and thermalmonitord ignores it; PM7250B BCL is at 2:1d00 (vbat 3200/3100/3000mV, ibat 5500/6000mA). Recommendation: NO-GO on full ApplePPM (false-throttle risk on uncalibrated SOC); optional read-only BCL status in sweet_chg_state only if needed for SYS-02.
- 2026-12-09 11:50 PWR-07/gemini [rsys10b-cold (4CDD48C0)]: closed (No-Go on Phase 2 ApplePPM; battery OCV/impedance calibration + optional read-only BCL telemetry split to PWR-08)
