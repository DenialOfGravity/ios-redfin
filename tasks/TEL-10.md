# TEL-10: VoLTE / Wi-Fi calling research

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/TEL-10` (worktree `~/wt/TEL-10`) |
| Priority | tier 4 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 2/5 / 5/5 |
| Estimate | 2 (research) agent-days |
| Phone use | none |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | none |
| Kernel changes | commits on `task/TEL-10` in `xnu/src` (no patch numbers any more); old reserved range none (no kernel patches expected; ask the coordinator if you need one) |

## Read
- claude/redfin-modem-plan-2026-11-13.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Calls run circuit-switched. 3G networks are being switched off across Europe, so CS fallback goes to 2G or disappears; VoLTE matters long-term. On iPhones IMS runs on the AP (CommCenter's IMS stack); on the Pixel the modem's IMS stack is driven by Android's ims service.

## Goal
A research report: which side would run IMS (modem-side IMS via QMI IMSA/IMSS like Android, or Apple's AP-side stack), what carrier provisioning each needs, rough size. No code.

## Steps
1. Read the stock vendor ims config names (PF/Stock), QMI IMS services the modem exposes (from our QMI service list).
2. Check what CommCenter's IMS path expects from the baseband on an Intel/Qualcomm iPhone X.

## Done when
Report with a recommendation and size.

## Out of scope
Implementation.

## Result log
