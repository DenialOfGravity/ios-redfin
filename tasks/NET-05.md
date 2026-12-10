# NET-05: AirDrop / AWDL research

| | |
|---|---|
| State | doing |
| Owner | NET-05/pi |
| Branch | `task/NET-05` (worktree `~/wt/NET-05`) |
| Priority | tier 4 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 2/5 / 5/5 |
| Estimate | 2 (research) agent-days |
| Phone use | none |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | SYS-03 (wifip2pd loop) |
| Kernel changes | commits on `task/NET-05` in `xnu/src` |

## Read
- claude/redfin-inventory-2026-11-16.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Never tried. AirDrop needs AWDL (Apple Wireless Direct Link) in the Wi-Fi driver: a second virtual interface (awdl0) with Apple's own channel-sequencing and action frames, normally done by Broadcom firmware. The WCN3990 has no AWDL; OWL (open source, userland AWDL on monitor mode + injection) is the only precedent. wifip2pd loops every 10 s (likely because awdl0 is absent).

## Goal
Feasibility report: can the WCN3990 do monitor + injection + fast channel switching enough for an OWL-like AWDL in the kernel; what wifip2pd expects from the driver; size estimate.

## Steps
1. Read OWL's design (public paper/code) and what apple80211 ioctls wifip2pd uses (from the dyld cache on the PC).
2. Check WCN3990 firmware features (monitor mode, raw tx) from public ath10k docs.

## Done when
Report.

## Out of scope
Implementation.

## Result log
- 2026-12-10 02:13 NET-05/pi [rtr-0025 (6606E940)]: starting desk research: AWDL/AirDrop feasibility on WCN3990 and wifip2pd apple80211 expectations
