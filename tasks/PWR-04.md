# PWR-04: Charging: charger detection and fast-charge policy

| | |
|---|---|
| State | done |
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
| Kernel changes | commits on `task/PWR-04` in `xnu/src` |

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
- 2026-12-09 10:08 PWR-04/gemini [rpwr04a (69CC646B)]: merged to main (rpwr04a verified, kern.uuid 69CC646B-2332-3D6E-AC1A-C1330371018F, metal all on hm, panic 0, USB 3.0 SS up): Type-C Rp 3.0A now sets 2000 mA ICL (kern.sweet_chg_rp3_ma 1500..3000 mA, AICL active) instead of 1500 mA cap and applies on pure Type-C ports without waiting for BC1.2 APSD; added kern.sweet_chg_state live status (verified on PC SDP port: plugged=1 port=SDP rp=Rp-std cc=CC2 state=fast icl=900/900/900mA fcc=2000mA fv=4450mV batt=4444mV(+151mA) temp=26.9C zone=normal pdphy=00:00); SweetBattery now publishes real QG SDAM battery temperature (2690 = 26.9 C instead of static JEITA 2500) and live AdapterDetails (Watts/Current/Voltage/Description/FamilyCode) to iOS. USB-PD scoped: PM7250B 0x1704:0x1705 reads 00:00 via APPS SPMI (PD PHY not handled; 9V PD negotiation requires SPMI IRQ or TCPC + PD 3.0 policy engine, while 5V/3A Rp 3.0A works via hardware CC). Waiting on owner wall-charger / USB-PD plug test to record measured currents per charger type and confirm iOS battery UI.
- 2026-12-09 10:46 PWR-04/gemini [rpwr04a (69CC646B)]: USB cable measurement & 39-min stability on rpwr04a (merged to main, uptime 2351s, metal all on hm, usb rtt 1.1ms, 0 panics): PC USB 3.0 SDP (Rp-std, CC2) sweep: sdp_ma=900 -> icl=900/900/900mA (850-900mA AICL), batt=4432mV (+13..+17mA terminate, +151mA fast), temp=26.9C; sdp_ma=500 -> icl=1500/500/500mA, batt=4427mV (-39mA); chg=0 -> clean ABL restore 500mA, chg=1 -> clean re-apply 900mA. Open point: owner physical plug test with wall charger (DCP) and USB-C/PD brick (Rp 1.5A / Rp 3.0A) + visual iOS Battery UI check.
- 2026-12-10 01:24 PWR-04/claude [rtr-0023 (4D4FF9BA)]: owner plug test on rtr-0023 (2026-12-10, kern.uuid 4D4FF9BA): USB-C fast charger detected as OCP (APSD 02) Rp3.0 (snk 02) at 801.6 s -> ICL 2000 mA, AICL 2000 mA, FCC 2000, battery +670 mA at 4476 mV while in taper (battery 98-99%, so taper-limited, not the charger limit); unplug restored ABL values cleanly (831.8 s); PC SDP replug -> ICL 900 mA, +236..+386 mA (836.8 s onward); on battery -428..-631 mA. SweetBattery ext=1 chg=1 when plugged. Owner closed the task. Not done here (follow-up if wanted): 9 V USB-PD (PD PHY 0x1704/0x1705 reads 00:00, needs a PD policy engine), and a full-current measurement from a low state of charge.
