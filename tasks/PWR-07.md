# PWR-07: Research & design: ApplePPM Peak Power Manager backed by SM7250 PMIC BCL

| | |
|---|---|
| State | todo |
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
