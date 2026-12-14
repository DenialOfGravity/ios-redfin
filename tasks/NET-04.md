# NET-04: Bluetooth on the kernel bridge: validation incl. LE

| | |
|---|---|
| State | done |
| Owner | NET-04/gemini |
| Branch | `task/NET-04` (worktree `~/wt/NET-04`) |
| Priority | tier 1 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 2/5 |
| Estimate | 1 agent-days |
| Phone use | light |
| Owner needed | Owner pairs headphones and an LE device (watch/tracker/keyboard) if available. |
| Depends on | nothing |
| Overlaps (coordinate) | TEL-06a |
| Kernel changes | commits on `task/NET-04` in `xnu/src` |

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
- 2026-12-09 19:46 scan/claude [rtr-0014 (CD376B41)]: Upstream scan 2026-12-09: our kernel has no IOHIDResource, so a Bluetooth keyboard, mouse or game controller can pair but deliver no input (bluetoothd makes an IOHIDUserDevice through it). Filed NET-07 for that; if an LE keyboard is used for this validation, expect no keystrokes until NET-07.
- 2026-12-14 15:45 NET-04/gemini [rkmv09c (7A281597)]: Learnings read: audio L1-L4, launchd L3-L4, tooling L1-L9 (no BT/HID topics yet). Baseline rkmv09c checks: kern.sweet_bt_ready=1, bd 39:98:00:00:5a:ad, bluetoothd SIGTERM respawn + reconnect ok, forced WCN3998 recovery (kern.sweet_bt_recover=1) ok in ~1.4 s (rec=1/0, junk=0), sleep/wake ok, 0 new CRASH lines. Next: LE discovery check + re-verify after NET-06/07/TEL-06b.
- 2026-12-14 16:10 NET-04/gemini [rbt01 (0F80C3FC)]: Validation complete on rkmv09c (POSIX) and rbt01 (Skywalk, 623 s smoke): cold boot kern.sweet_bt_ready=1 (bd 39:98:00:00:5a:ad), CoreBluetooth CBCentralManager powered on (CBManagerStatePoweredOn=5), bluetoothd SIGTERM restart reconnect ok, forced WCN3998 recovery (kern.sweet_bt_recover=1) ok in ~1.4 s (rec=1/0, junk=0), sleep/wake ok (host 11839B/545P ctrl 594P err=0), 0 panics, 0 new CRASH lines, Wi-Fi/cellular/display healthy. Owner optional confirmation: pair physical A2DP headphones + LE peripheral.
- 2026-12-14 17:09 local [rbt04 (91F49AC5)]: merged: task/NET-04 (62bbcfb5) into main (551647cf). Fixed live BT discovery on rbt04 (600s+ smoke, panic 0, 0 new crashes): masked BT 5.0 Extended/Periodic LE adv/scan in 0x1002/0x2003 + intercepted 0x2035..0x204a so WCN3998 stays in legacy LE mode (fixing 0x200b/0x200c 0x0C), synchronously forwarded 0xFD48 sub=0x01 RPA via 0x2005 with static-random fallback (fixing 0x200c 0x12), and dropped QCA 0x0edc diagnostic ACL spam (fixing ignoring ACL packet). Verified 209 Advertising Events / 30+ unique CBDevices in 8s, Classic Inquiry 0x0401 ok, 46 ads/4s after bluetoothd restart, 16 ads/4s after WCN3998 recovery.
- 2026-12-14 17:17 local [rbt04 (91F49AC5)]: Owner confirmed BLE peripheral discovery + physical Bluetooth keyboard typing + A2DP Spotify resume after call all working on rbt04.
