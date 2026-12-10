# NET-06: Research & design: native Bluetooth host transport (Skywalk and stock BlueTool)

| | |
|---|---|
| State | doing |
| Owner | NET-06/pi |
| Branch | `task/NET-06` (worktree `~/wt/NET-06`) |
| Priority | tier 4 of 4 |
| Category | Userland -> kernel |
| Value / complexity | 2/5 (eliminates the last 2 Bluetooth userland plist overrides: custom bluetool stub and BT_HCI_TRANSPORT env var) / 4/5 |
| Phone use | none for Phase 1 (desk research); light for Phase 2 if Go |
| Owner needed | no |
| Depends on | NET-04 (validate current kernel BT bridge first) |
| Related | NET-04, TEL-06a, TEL-06b |
| Kernel changes | none in Phase 1; commits on `task/NET-06` in `xnu/src` (`sweet_bt.c`, `sweet_btbridge.c`, `SweetBTNub.cpp`) if Phase 2 proceeds |

## Problem

From the 2026-12-06 kernel-completeness audit (`main` `82ba1b25`):
Even though WCN3998 bring-up, firmware loading, and H4/IBS/VSC bridging are 100% in kernel (`xnu/src/bsd/dev/sweet_bt.c`, `sweet_btbridge.c`, `SweetBTNub.cpp`), two non-native `launchd.plist` workarounds remain:
1. **`com.apple.BlueTool` is redirected to `/var/local/bin/bluetool -R`** (`phone/bt/bluetool.c`), and `sweet_bt.c:9` writes `/private/var/tmp/btd-bridge.pid` solely for it, because stock `/usr/sbin/BlueTool` expects Broadcom Wi-Fi/BT vendor IDs (`MobileGestalt` `WifiVendor` + Broadcom bus chip ID) and runs Broadcom patchram scripts (failing with `NO_FW_FOUND`, result 13 on WCN3998).
2. **`com.apple.bluetoothd.plist` sets `EnvironmentVariables` `BT_HCI_TRANSPORT=H4BC:POSIX:com.apple.uart.bluetooth,3000000`** because XNU exposes the POSIX kernel control `com.apple.uart.bluetooth` instead of `bluetoothd`'s default Skywalk transport `com.apple.uart.sk.bluetooth`.

## Goal

Phase 1 desk research & Go/No-Go assessment:
1. Check whether `SweetBTNub.cpp` / `RedwoodWLAN.cpp` + `sweet_bt.c` can satisfy stock `/usr/sbin/BlueTool` cleanly (reporting a Broadcom chip identity to `BlueTool` while `sweet_bt.c` intercepts and ACKs Broadcom patchram VSCs without touching the WCN3998 — and verify this does NOT break `wifid` or `bluetoothd` HCI state).
2. Check what `com.apple.uart.sk.bluetooth` (Skywalk nexus / channel) requires in XNU (`xnu/src/bsd/skywalk/`) vs keeping `BT_HCI_TRANSPORT=H4BC:POSIX:com.apple.uart.bluetooth,3000000`.
3. Decide Go/No-Go for each half independently (avoid high-risk Broadcom spoofing if it degrades `wifid` or `bluetoothd` stability).

## Steps

1. Inspect `/usr/sbin/BlueTool` and `/usr/sbin/bluetoothd` (from the iOS 16.7 rootfs / `ios-asteroids` notes) for exact `WifiVendor` / IOKit properties and patchram HCI sequences `BlueTool` executes for `boot`, `init`, and `deepsleep`.
2. Check whether `bluetoothd` reads `BT_HCI_TRANSPORT` or any IOKit/DT property (`transport-encoding` in `SweetBTNub.cpp`) that can select the POSIX `com.apple.uart.bluetooth` transport natively without editing `com.apple.bluetoothd.plist` (or what a minimal Skywalk `com.apple.uart.sk.bluetooth` provider requires).
3. Write the Phase 1 Go/No-Go findings into `tasks/NET-06.md`.

## Done when

Phase 1 Go/No-Go report committed to `tasks/NET-06.md` covering both stock `BlueTool` feasibility and `BT_HCI_TRANSPORT` / Skywalk options.

## Stop and report if

Phase 1 finishes (stop at Go/No-Go gate before changing `SweetBTNub`, `RedwoodWLAN`, or `launchd.plist`).

## Result log
- 2026-12-10 02:09 NET-06/pi [rtr-0025 (6606E940)]: starting Phase 1 research: stock BlueTool requirements and BT_HCI_TRANSPORT / Skywalk options
