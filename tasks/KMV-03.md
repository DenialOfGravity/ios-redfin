# KMV-03: fastrpcd audit (ADSP FastRPC)

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/KMV-03` (worktree `~/wt/KMV-03`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Userland -> kernel |
| Value / complexity | 2/5 / 2/5 |
| Estimate | 1 (audit) agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | SEN-01, LOC-03, MED-06 |
| Kernel changes | commits on `task/KMV-03` in `xnu/src` (no patch numbers any more); old reserved range none (no kernel patches expected; ask the coordinator if you need one) |

## Read
- ctx running (fastrpcd build ref)
- ctx find fastrpc

## Where it stands (2026-11-26; verify on the phone before relying on it)
fastrpcd is one of three userland hardware daemons left (with venusd and sweetfpcd). Unknown what uses it now that sensors moved into the kernel (1306).

## Goal
Know who uses fastrpcd and whether it can be dropped, moved into the kernel (Linux keeps FastRPC transport in the kernel and only the remote-call library in userland), or left.

## Steps
1. Check its clients (open sockets/devices, logs, which features break when it's stopped for 2 min: audio, sensors, camera?).
2. Report with a recommendation and size.

## Done when
Report.

## Stop and report if
Stopping it only temporarily (restart after).

## Result log
