# PWR-04: Charging: charger detection and fast-charge policy

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/PWR-04` (worktree `~/wt/PWR-04`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 3/5 |
| Estimate | 2-3 agent-days |
| Phone use | light |
| Owner needed | Owner plugs a wall charger (and USB-PD charger if available). |
| Depends on | nothing |
| Overlaps (coordinate) | PWR-03 |
| Kernel changes | commits on `task/PWR-04` in `xnu/src` (no patch numbers any more); old reserved range 1630-1639 |

## Read
- claude/redfin-later-list.md (Charging entry)
- ctx sysctl chg

## Where it stands (2026-11-26; verify on the phone before relying on it)
Charging works but slowly: from PC ports always SDP; boot.conf has chg 1, chg_sdp_ma 900. sweetchg=1 enables a policy (1.5-2 A on DCP/CDP/USB-C Rp). USB-PD negotiation status unknown. Repo docs wrongly say charging doesn't work (owner: update docs at some point). The kernel must never auto-return to fastboot on battery/thermal.

## Goal
Correct charger type detection and current for SDP/CDP/DCP/Type-C Rp/PD; iOS shows charging state and battery % correctly; repo docs fixed.

## Steps
1. Check what the PM7250B charger driver does now per charger type (ctx find in the charger code).
2. USB-PD: is the PD PHY handled at all? If not, scope it (the PD controller is in the PMIC; Linux qcom pmic typec/pd drivers as public reference).
3. Owner plug tests (OWNER ACTION). Fix the docs line in NOTES/README.

## Done when
Measured currents per charger type; iOS battery UI correct.

## Stop and report if
Thermal behaviour must stay throttle-only (no shutdown/fastboot).

## Out of scope
Wireless (PWR-05).

## Result log
