# TEL-13: Status bar missing cellular item (cellularRadioCapabilityEnabled = NO)

| | |
|---|---|
| State | doing |
| Owner | TEL-13/antigravity |
| Branch | `task/TEL-13` (worktree `~/wt/TEL-13`) |
| Priority | - |
| Value / complexity | 3/5 / 3/5 |
| Phone use | light (oslog CommCenter + SpringBoard, possible kernel/DT/baseband check) |
| Owner needed | no |
| Depends on | nothing |
| Related | TEL-02, TEL-03, TEL-11, TEL-12, DSP-04, DSP-05; `pa learnings cellular` |
| Kernel changes | commits on `task/TEL-13` in `xnu/src` if kernel/DT change is needed |

## Problem

Split out from DSP-05 item 8 (pre-existing cellular status-bar regression, not a display bug; `pa learnings cellular` L4,
2026-12-05).

CommCenter reaches SIM Ready (auto PIN unlock after one `QMI_ERR_DEVICE_NOT_READY` retry) and registers on LTE
(`kRegisteredRoaming`) ~60 s after boot with NAS `SIG_INFO` present, yet SpringBoard's `STTelephonyStatusDomainData`
keeps `cellularRadioCapabilityEnabled = NO` and `"No Service / Searching"` (occasionally `"Emergency Only"` -> SOS
glyph). With `cellularRadioCapabilityEnabled = NO`, the notch status bar drops the cellular item entirely.

Same behaviour observed on both `rdsp02d` (`218D689C`) and `rdsp04b` (`C2A1817F`). The owner notes this has been broken
since cellular moved into the kernel (TEL-12); TEL-02/TEL-03 previously had working signal bars and carrier name on
home/lock screen via `1440-redfin-dt-baseband.patch` (still present in the tree). The separate 5-minute CommCenter
data-connection reset loop is tracked in TEL-11.

## Goal

Restore `cellularRadioCapabilityEnabled = YES` and accurate cellular registration / signal bars in SpringBoard's
`STTelephonyStatusDomainData` natively (no SpringBoard or CommCenter binary patches).

## Steps

1. Compare `CommCenter` and `SpringBoard` (`SystemStatus` / `STTelephonyStateProvider`) oslog on `rdsp04b` against what
   TEL-03 saw on `rint1129p1c` (`1440-redfin-dt-baseband.patch`, `IODeviceTree:/baseband`, `CoreTelephony` radio
   capability / `CTServerConnection`).
2. Identify what changed between TEL-03 (working bars) and TEL-12 (in-kernel real ABM boot) that makes CoreTelephony /
   SystemStatus report `cellularRadioCapabilityEnabled = NO` despite CommCenter LTE registration.
3. Fix the root cause in our kernel/driver/DT/config (never patch Apple binaries) and verify bars + carrier name on
   home and lock screen across cold boots and SpringBoard resprings.

## Done when

- `STTelephonyStatusDomainData` reports `cellularRadioCapabilityEnabled = YES`, registered status, carrier name, and
  signal bars on home and lock screen across cold boot and SpringBoard resprings.
- 10-min smoke test passes with no regressions in calls, SMS, or data.

## Stop and report if

- Fixing it would require patching SpringBoard, SystemStatus, or CommCenter binaries.

## Result log
- 2026-12-06 11:44 TEL-13/antigravity [rgpu16c (B5AF667C)]: starting: created worktree ~/wt/TEL-13; phone held by STR-10/antigravity so starting offline analysis on logs/dsp04-cell and xnu/src
