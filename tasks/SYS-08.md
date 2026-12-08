# SYS-08: USB gadget soft-reattach, link-loss recovery, and missing USB features

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-08` (worktree `~/wt/SYS-08`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (remote USB recovery without physical replug + fills remaining USB gadget/host gaps) / 3/5 |
| Phone use | medium (kernel RAM boot + USB reconnect / host-mode accessory tests) |
| Owner needed | optional (physical replug / USB-C accessory tests for Phase 2) |
| Depends on | nothing |
| Related | PWR-04, RES-01 |
| Kernel changes | commits on `task/SYS-08` in `xnu/src` (`xnu/src/bsd/dev/sweet_usb.c`, DWC3 / Type-C / host controller) |

## Problem

1. **Silent USB dropouts require physical replug or reboot:** On 2026-12-08, `ue0` (`192.168.7.2`) stopped responding at 16:33 and disappeared from Windows (`usbipd list` / `Get-PnpDevice -PresentOnly`) while the phone stayed healthy on Wi-Fi. All `kern.sweet_usb_*` recovery counters remained `0` (`resets=0`, `rearms=0`, `stuck=0`) — `sweet_usb.c` only recovers on an explicit bus reset or stuck TX frame, and has no software trigger to drop/re-assert `DCTL.RunStop` to force re-enumeration remotely over Wi-Fi.
2. **Missing general USB features:** Beyond CDC-ECM (`ue0`) + NETLOG, the USB stack still lacks standard device/host capabilities:
   - Software soft-disconnect / re-enumerate sysctl (`kern.sweet_usb_reattach`) and DWC3 `DSTS` link-state / prolonged-silence watchdog.
   - USB gadget features: USB 3.x / SuperSpeed negotiation (if still HS-only), Apple usbmuxd / Lockdown / AFC / composite gadget support, clean suspend/resume handling when host sleeps or Windows USB Selective Suspend triggers.
   - USB-C host / OTG role switching (DRD): USB-C audio adapters, HID keyboards/mice, USB mass storage / Files integration, and clean coordination with `PWR-04` Type-C / PD charger detection.

## Goal

1. **Phase 1 (immediate reliability):** Add a safe `kern.sweet_usb_reattach` sysctl (toggles DWC3 `DCTL.RunStop` 0 → wait ~200 ms → 1, tears down endpoints cleanly via existing 1045 path) plus a DWC3 link-state (`DSTS`) / silent-disconnect diagnostic + optional auto-recovery watchdog so a wedged USB link can be recovered remotely over Wi-Fi without touching the cable.
2. **Phase 2 (missing USB features audit & roadmap):** Audit `xnu/src/bsd/dev/sweet_usb.c` and the SM7250 DWC3 / Type-C PHY setup against remaining USB gaps (suspend/resume, SuperSpeed, usbmuxd/composite gadget, OTG/host mode for USB-C audio/HID/storage) and implement prioritized items cleanly.

## Steps

1. Inspect `xnu/src/bsd/dev/sweet_usb.c` (`DCTL`/`DSTS`, endpoint teardown, 1045 recovery path) and DWC3 PHY/clock state on silent host disconnect.
2. Implement `kern.sweet_usb_reattach` sysctl (write `1` to soft-disconnect, reset endpoints, wait ~200 ms, re-assert `RunStop`, log `DSTS` before/after) and test remotely over Wi-Fi (`pa sh 'sctl kern.sweet_usb_reattach 1'`) + verify `usbipd` re-enumerates `Sweet iOS (USB Ethernet)`.
3. Add `DSTS` link-state readback sysctl (e.g., `kern.sweet_usb_state`) and evaluate an opt-in or default link-loss / suspend-recovery watchdog that does not disrupt active `ue0` traffic or `netlog`.
4. Audit missing USB features (host suspend/resume, SuperSpeed, composite/usbmuxd, USB-C DRD host mode for audio/HID/storage) and either implement or split follow-up tasks as appropriate.

## Done when

- `sctl kern.sweet_usb_reattach 1` over Wi-Fi cleanly forces host re-enumeration of `ue0` (`192.168.7.2`) without kernel panic, TX hang, or physical replug.
- `kern.sweet_usb_state` (or `pa snap`) exposes DWC3 link state and disconnect reason so silent dropouts are immediately diagnosable.
- Missing USB features are audited with concrete implementation or scoped follow-up tasks.

## Stop and report if

- Toggling `DCTL.RunStop` wedges the SM7250 QUSB2/QMP PHY or requires a full DWC3 controller soft-reset + PHY re-init.
- Host-mode (DRD) work conflicts with `PWR-04` Type-C / PD VBUS control.

## Result log

- **2026-12-08:** Task filed after USB (`192.168.7.2`) dropped silently at 16:33 (`resets=0`, `rearms=0`, `stuck=0`, absent from Windows `usbipd list` even after hub restarts) while phone remained healthy on Wi-Fi.
