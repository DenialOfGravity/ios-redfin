# NET-06: Research & design: native Bluetooth host transport (Skywalk and stock BlueTool)

| | |
|---|---|
| State | done |
| Owner | NET-06/gemini |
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

### Report: Phase 1 Desk Research & Go/No-Go (2026-12-10)

#### 1. Stock `/usr/sbin/BlueTool` Feasibility (`bt-BlueTool` disassembly) -> **NO-GO**

- **What stock `BlueTool` requires:**
  1. Calls `MGCopyAnswer(kMGQWifiVendor)` (`0x1000403d0`), which reads `vendor-id` from IORegistry service `AppleOLYHAL` (confirmed in `libMobileGestalt.dylib`: `"failed to fetch wifi vendor (no AppleOLYHAL node)"`).
  2. Matches the returned Broadcom chip/module ID against an embedded ~7 MB table of **Broadcom-only** HCD firmware blobs (`BCM4345C1`, `BCM4350`, `BCM4355C0`, `BCM4357B1` Murata/USI/TDK). If unmatched, it loops in `fwPos == NO_FW_FOUND` (`0x10001665c`, result 13) waiting on Wi-Fi.
  3. On `RunBuiltinScript` (`boot`, `init`, `deepsleep`), opens POSIX `com.apple.uart.bluetooth` (`0x10001d00c`) and executes Broadcom-proprietary HCI VSC patchram scripts (Download_Minidriver `0xFC2E`, Write_RAM `0xFC4C`, Launch_RAM `0xFC4E`, Update_Baudrate `0xFC18`, Sleep_Mode `0xFC27`).
- **Why spoofing `AppleOLYHAL` + faking Broadcom patchram is No-Go:**
  - Publishing a spoofed `AppleOLYHAL` (`vendor-id=0x14e4`, `device-id=0x4488`, `compatible="wlan-pcie,bcm4357"`) alters `MobileGestalt` `WifiVendor` / `WifiChipset` system-wide, creating unnecessary risk to `wifid` and `PurpleCoexManager` on WCN3990.
  - Emulating Broadcom's multi-megabyte patchram + deepsleep VSC state machine inside `sweet_bt.c` purely to discard every packet adds brittle fake-chip complexity with zero runtime benefit over our 180-line XPC responder (`phone/bt/bluetool.c`).
  - **Low-cost cleanup instead:** Have `phone/bt/bluetool.c` check `sysctlbyname("kern.sweet_bt_ready")` directly instead of `/private/var/tmp/btd-bridge.pid`, letting `sweet_bt.c` drop PID-file creation altogether.

#### 2. Native `bluetoothd` Transport (`BT_HCI_TRANSPORT` vs Skywalk `com.apple.uart.sk.bluetooth`) -> **GO (after `NET-04`)**

- **Can IOKit `transport-encoding` select POSIX `com.apple.uart.bluetooth` natively? No.**
  - Disassembly of `bt-bluetoothd` (`0x1001561b8..0x100156420`, jump table at `0x100677370`) shows that when `BT_HCI_TRANSPORT` is unset, `bluetoothd` reads `transport-encoding` from `"marconi-bt"` or `"bluetooth"` (`0x1000e7608`):
    - `0`: USB, `1`: H4, `2`: H4DS, `3`: H4BC (D22AP), `4`: H5, `5`: BCSP (unsupported -> USB), `6`: APPLEBT, `7`: PCIe / PCIe Skywalk (`AppleConvergedIPCSkywalkInterface`).
  - All four UART modes (`1..4`) share serial backend `0x100844148`, which hardcodes control name `"com.apple.uart.sk.bluetooth"` (`0x100066ca8`) — `"com.apple.uart.bluetooth"` does not appear anywhere in `bluetoothd`.
- **Exact `com.apple.uart.sk.bluetooth` Skywalk handshake (verified at `0x100066ce4..0x100067160`):**
  1. Opens a standard `PF_SYSTEM` / `SYSPROTO_CONTROL` stream socket (`socket(32, 1, 2)`), resolves `"com.apple.uart.sk.bluetooth"` via `ioctl(CTLIOCGINFO)`, and calls `connect()`.
  2. `setsockopt(fd, SYSPROTO_CONTROL (2), 0x800c5414, &cfg, 12)` passing 12 bytes from `0x100675260`: `{ uint32_t buf_size = 1024; uint32_t rx_slots = 63; uint32_t tx_slots = 63; }`.
  3. `getsockopt(fd, SYSPROTO_CONTROL (2), 0x40105412, &nexus_uuid, &16)` retrieving a 16-byte `uuid_t`.
  4. Calls `os_channel_create(nexus_uuid, 0)`, registers `os_channel_get_fd(ch)` on read/write `kqueue`s, and exchanges H4 frames over the Skywalk RX/TX rings.
- **XNU readiness (already built!):**
  - `xnu/src/config/MASTER.arm64.sweet` **already enables `CONFIG_SKYWALK` and `config_nexus_kernel_pipe`** (`xnu/src/bsd/skywalk/nexus/kpipe/nx_kernel_pipe.c`, with a complete kernel-provider reference in `nx_kpipe_loopback.c`).
  - Implementing `"com.apple.uart.sk.bluetooth"` in `sweet_btbridge.c` (~200–300 lines) registers a `NEXUS_TYPE_KERNEL_PIPE` provider, allocates/binds an instance on `0x800c5414`, returns its `uuid_t` on `0x40105412`, and maps `sync_tx`/`sync_rx` onto the existing `h2b`/`b2h` rings — plus enables `SweetBTNub` `"bluetooth"` (`transport-encoding=3`) by default so `BT_HCI_TRANSPORT` can be dropped from `com.apple.bluetoothd.plist` (while keeping `com.apple.uart.bluetooth` alive as a fallback).

#### 3. Phase 1 Go/No-Go Summary

- **Stock `/usr/sbin/BlueTool` (Broadcom spoofing): NO-GO.** Keep `phone/bt/bluetool.c` (and optionally replace `/private/var/tmp/btd-bridge.pid` with `kern.sweet_bt_ready`).
- **Skywalk `com.apple.uart.sk.bluetooth` (retire `BT_HCI_TRANSPORT` env var): GO (~1–2 agent-days, opt-in sysctl/boot-arg, gated on `NET-04` validation first).**
- 2026-12-10 02:13 NET-06/pi [rtr-0025 (6606E940)]: OWNER ACTION: Phase 1 report committed (stopped at Go/No-Go gate): (1) Stock BlueTool = NO-GO (requires AppleOLYHAL Broadcom WifiVendor + ~7 MB Broadcom patchram VSC emulation; keep bluetool.c, optionally switch btd-bridge.pid -> kern.sweet_bt_ready); (2) Skywalk com.apple.uart.sk.bluetooth = GO (clean 2-sockopt 0x800c5414/0x40105412 -> NEXUS_TYPE_KERNEL_PIPE handshake verified in bluetoothd, and CONFIG_SKYWALK + kpipe are already compiled in MASTER.arm64.sweet). Approve Phase 2 (after NET-04) to proceed.
- 2026-12-10 09:50 owner-sync/pi [rtr-0047 (D63E98B6)]: Owner approval (2026-12-10): Phase 2 GO for Skywalk com.apple.uart.sk.bluetooth (NEXUS_TYPE_KERNEL_PIPE behind opt-in switch; remove BT_HCI_TRANSPORT from com.apple.bluetoothd.plist once verified while keeping POSIX com.apple.uart.bluetooth as fallback; keep phone/bt/bluetool.c and switch btd-bridge.pid -> kern.sweet_bt_ready; stock BlueTool remains NO-GO). Ready for implementation.
- 2026-12-14 15:45 NET-06/gemini [rkmv09c (7A281597)]: Learnings read: launchd L3-L4, tooling L1-L9 (no BT topic yet). Starting Phase 2 implementation: Skywalk com.apple.uart.sk.bluetooth (NEXUS_TYPE_KERNEL_PIPE) in sweet_btbridge.c, SweetBTNub default bluetooth nub when btbridge=1, bluetool.c kern.sweet_bt_ready check, and launchd.plist without BT_HCI_TRANSPORT.
- 2026-12-14 16:10 NET-06/gemini [rbt01 (0F80C3FC)]: merged: task/NET-06 (84a91554) into main (32f9802e); verified on rtr-0072 + rbt01 (623 s smoke, panic 0, 0 new crashes). Skywalk com.apple.uart.sk.bluetooth active natively without BT_HCI_TRANSPORT (ctl=3 ch=3 open=1 buf=1024 slots=64/64 tx=11843B/546S rx=34716B/576S err=0); bluetool queries kern.sweet_bt_ready directly (no btd-bridge.pid); POSIX com.apple.uart.bluetooth kept as fallback; docs/devices/redfin.md + docs/learnings/bluetooth.md updated.
