# PWR-05: Wireless and reverse charging research

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/PWR-05` (worktree `~/wt/PWR-05`) |
| Priority | tier 4 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 1/5 / 4/5 |
| Estimate | 1 (research) agent-days |
| Phone use | none |
| Owner needed | no |
| Depends on | PWR-04 |
| Overlaps (coordinate) | none |
| Kernel changes | commits on `task/PWR-05` in `xnu/src` (no patch numbers any more); old reserved range none (no kernel patches expected; ask the coordinator if you need one) |

## Read
- claude/redfin-inventory-2026-11-16.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Pixel 5 has Qi wireless charging and reverse 'Battery Share' (IDT P9382-type receiver/transmitter on I2C). Never tried.

## Goal
Report: chip, bus, what basic Qi receive needs (often works autonomously once the charger path accepts the wireless input), what iOS needs to show it.

## Steps
1. Stock devicetree + vendor driver names (PF/Stock) for the wireless chip.
2. Report only.

## Done when
Report.

## Result log
