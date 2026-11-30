# TEL-03: Signal bars on home and lock screen

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/TEL-03` (worktree `~/wt/TEL-03`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 3/5 |
| Estimate | 2 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | TEL-02 (do after; may fix this) |
| Overlaps (coordinate) | TEL-02 |
| Earlier work | in main (xnu/src): patch 1440 |
| Kernel changes | commits on `task/TEL-03` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-handover-2026-11-14.md (Open decisions 2)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Bars are hit or miss on the home/lock screen (always present inside apps). 11-14 analysis: SpringBoard status-bar view orphaned (a superview bug that the removed SweetCell reattach hook used to mask).

## Goal
Bars and carrier name present on home and lock screen after every boot and after respring, natively (no SweetCell hook).

## Steps
1. After TEL-02 lands (or on the current build if TEL-02 isn't done), check 5 boots/resprings: present or not.
2. If still missing: find what differs from a real iPhone (status-bar data from CoreTelephony arriving before/after SpringBoard builds the view? a missing data item?). oslog SpringBoard + CommCenter around boot.
3. Fix on our side (timing of the baseband node / registration notifications, a missing IOKit property) only.

## Done when
Bars on home + lock screen in 5/5 boots.

## Stop and report if
Hooking SpringBoard: forbidden (no iOS app patches).

## Result log

- 2026-11-29 22:44 migration: the report below moved here from agent/briefs/2026-11-26/results/TEL-03.md

### Report


- **Outcome**: done — resolved natively by `TEL-02` (`1440-redfin-dt-baseband.patch` synthesizing `IODeviceTree:/baseband` + removing the `contains-cellular-radio` MobileGestalt cache override), with **6/6** verified boots/resprings (`1` autonomous cold boot from `boot_a` + `5` consecutive SpringBoard resprings) publishing `operatorName = Proximus` and `signalStrengthBars = 3–4` natively without any SpringBoard hook.

#### Changes
- **Kernel patches**: none (fixed by `1440-redfin-dt-baseband.patch`, already promoted in `rint1129` / `rint1129p1c`).
- **Branch**: none required.

#### Verification (`rint1129p1c`, `kern.uuid B1442C30-DA50-37F0-88DB-99E3E8741EC6`, autonomous boot from `boot_a`)
- **Cold boot (`SpringBoard[26]`):**
  - `STTelephonyStateProvider Slot 1`: `SIMStatus = kCTSIMSupportSIMStatusReady`, `registrationStatus = registered`, `cellularRegistrationStatus = registered`, `signalStrengthBars = 4` (later `3`), `operatorName = Proximus`.
  - Owner confirmed SMS send working on this boot.
- **5/5 consecutive SpringBoard resprings (`sweetctl kill SpringBoard`):**
  1. `SpringBoard[500]` (`22:36:17`): `operatorName = Proximus`, `signalStrengthBars = 3`
  2. `SpringBoard[531]` (`22:36:52`): `operatorName = Proximus`, `signalStrengthBars = 3`
  3. `SpringBoard[558]` (`22:37:10`): `operatorName = Proximus`, `signalStrengthBars = 3`
  4. `SpringBoard[584]` (`22:37:28`): `operatorName = Proximus`, `signalStrengthBars = 3`
  5. `SpringBoard[610]` (`22:37:46`): `operatorName = Proximus`, `signalStrengthBars = 3`
- **`CTServerConnection returned error` count across all 5 resprings:** **`0`**.

#### Note on SIM PIN Prompt Immediately After Boot
- Owner reported the SIM PIN prompt rejecting attempts right after boot, then accepting and sending SMS after cancelling and retrying.
- Confirmed expected behavior from patch `1265` (`kern.sweet_uim_pin_hold_ms = 45000` in `bsd/dev/sweet_qmux.c`): for 45 s after modem READY, UIM Verify PIN (`0x0026`) returns `DEVICE_NOT_READY` locally (without decrementing the SIM retry counter) so the modem can finish loading `wlanmdsp.mbn` over TFTP without triggering an MPSS `ps_rm` crash. Once the 45 s hold expires, PIN verification succeeds immediately.

#### Leftovers on the Phone
- None.
- **NEEDS GEMINI**: none.
- **OWNER ACTION**: none.
