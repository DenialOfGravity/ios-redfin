# RES-01: Never-tried feature sweep

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/RES-01` (worktree `~/wt/RES-01`) |
| Priority | tier 1 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 1/5 |
| Estimate | 1 agent-days |
| Phone use | heavy (interactive) |
| Owner needed | Some items need the owner (USB-C audio adapter, USB stick, BT LE device). |
| Depends on | nothing |
| Overlaps (coordinate) | many: report, don't fix |
| Kernel changes | commits on `task/RES-01` in `xnu/src` |

## Read
- claude/redfin-inventory-2026-11-16.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Never tried (11-16 inventory): ~~5 GHz Wi-Fi~~ (confirmed working — phone is constantly on 5 GHz; also verified in NET-02), hotspot, AirDrop, Bluetooth LE devices, MMS, VoLTE, Wi-Fi calling, eSIM, USB host, USB-C audio, shutdown/reboot from the UI, multi-hour uptime, memory-pressure behaviour, OIS/HDR/portrait/QR in Camera.

## Goal
A one-line verdict per item (works / fails how / can't test) with the evidence, so the owner can size the follow-ups (each one a new task: pa newtask). No fixing.

## Steps
1. Do each in a few minutes: open the Settings pane / feature, try it, watch klog/oslog for the 30 s around it.
2. ~~5 GHz: which band the current AP join uses (kern.sweet_wlan_stats / wifid oslog); join a 5 GHz SSID if the owner has one.~~ (Done: confirmed working, phone is constantly connected on 5 GHz; NET-02.)
3. QR: Camera pointed at a QR shown on the PC screen (owner) or skip.
4. Memory pressure: open 10-15 apps in sequence, check jetsam lines and that nothing hangs.
5. Shutdown/restart: DON'T trigger (PWR-06 decides the behaviour first). Just note what the UI offers.

## Done when
Result table, one row per item.

## Stop and report if
Anything that crashes the modem (airplane mode does: don't toggle it), any eSIM provisioning.

## Out of scope
Fixes.

## Result log
- 2026-12-08 RES-01/antigravity: Marked 5 GHz Wi-Fi closed/PASS per owner confirmation (phone is constantly connected on 5 GHz; also confirmed in NET-02).
- 2026-12-09 19:46 scan/claude [rtr-0014 (CD376B41)]: Upstream scan 2026-12-09, context for step 4 (memory pressure): the kernel is built with CONFIG_MEMORYSTATUS and XNU_TARGET_OS_OSX but without CONFIG_JETSAM or CONFIG_FREEZE (DEVELOPMENT_ARM64_SWEET bsd .CFLAGS), so iOS's band-based background-app kills and freezing do not exist here. Step 4 (open 10-15 apps, watch kills, hangs and compressor size) is the test that shows whether that matters. UniXNU's macOS VM patches (pageout balance gated on CONFIG_JETSAM, idle compressor for 4 KiB pages) do not apply.
