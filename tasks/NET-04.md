# NET-04: Bluetooth on the kernel bridge: validation incl. LE

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/NET-04` (worktree `~/wt/NET-04`) |
| Priority | tier 1 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 2/5 |
| Estimate | 1 agent-days |
| Phone use | light |
| Owner needed | Owner pairs headphones and an LE device (watch/tracker/keyboard) if available. |
| Depends on | nothing |
| Overlaps (coordinate) | TEL-06a |
| Kernel changes | commits on `task/NET-04` in `xnu/src` (no patch numbers any more); old reserved range none (no kernel patches expected; ask the coordinator if you need one) |

## Read
- ctx patches 1305
- claude-docs/redfin-wrapup-2026-11-25-xnu-bridges.md (section B.1) on disk

## Where it stands (2026-11-26; verify on the phone before relying on it)
btd-bridge moved into the kernel (1305) on 11-25; checked only kern.sweet_bt_ready=1 at cold boot. Media playback, pairing, reconnect after sleep, LE devices: not re-validated since the move.

## Goal
A short validation: pair, A2DP play 2 min, sleep/wake, reconnect, LE device discover/connect, controller recovery after bluetoothd restart.

## Steps
1. Run each check, note `kern.sweet_bt_stats` before/after, CRASH lines.
2. Owner pairs devices (OWNER ACTION) if none are paired.
3. File bugs as result rows; fix only one-liners.

## Done when
Result table.

## Stop and report if
Calls with BT: no (TEL-06a).

## Result log
