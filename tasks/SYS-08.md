# SYS-08: USB controller power-on on any boot, soft-reattach, and missing USB features

| | |
|---|---|
| State | done |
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

1. **No USB on normal/flashed boots (`docs/learnings/usb.md` L1):** On a normal (non-fastboot) boot of the flashed slot, ABL leaves the DWC3 USB controller powered off. `sweet_usb.c` only restarts a controller ABL left powered on in device mode (`kern.sweet_usb_irqs/rx_frames/tx_frames = 0`), so USB Ethernet is completely dead on cold/flashed boots until `pa to-fastboot` + RAM-boot.
2. **Silent USB dropouts require physical replug or reboot:** Even when booted via fastboot, `sweet_usb.c` only recovers on an explicit bus reset or stuck TX frame, and has no software trigger to drop/re-assert `DCTL.RunStop` to force re-enumeration remotely over Wi-Fi.
3. **Missing general USB features:** Beyond CDC-ECM (`ue0`) + NETLOG, the USB stack still lacks standard device/host capabilities:
   - Full DWC3 + QUSB2/QMP PHY + GCC clock/GDSC power-on in `sweet_usb.c` so USB works on **any** boot (flashed/cold boot as well as fastboot RAM-boot).
   - Software soft-disconnect / re-enumerate sysctl (`kern.sweet_usb_reattach`) and DWC3 `DSTS` link-state / prolonged-silence watchdog.
   - USB gadget features: USB 3.x / SuperSpeed negotiation (if still HS-only), Apple usbmuxd / Lockdown / AFC / composite gadget support, clean suspend/resume handling when host sleeps or Windows USB Selective Suspend triggers.
   - USB-C host / OTG role switching (DRD): USB-C audio adapters, HID keyboards/mice, USB mass storage / Files integration, and clean coordination with `PWR-04` Type-C / PD charger detection.

## Goal

1. **Phase 1 (cold-boot USB power-on):** Power on the SM7250 DWC3 USB controller, GCC clocks/GDSC, and QUSB2/QMP PHY from `sweet_usb.c` when ABL left them off, so `ue0` (`192.168.7.2`) comes up reliably on **any** boot type (flashed/cold boot and fastboot RAM-boot).
2. **Phase 2 (remote soft-reattach & diagnostics):** Add `kern.sweet_usb_reattach` sysctl (toggles DWC3 `DCTL.RunStop` 0 → wait ~200 ms → 1, tears down endpoints cleanly via existing 1045 path) plus a DWC3 link-state (`DSTS`) readback sysctl and optional silent-disconnect watchdog.
3. **Phase 3 (missing USB features audit & roadmap):** Audit `xnu/src/bsd/dev/sweet_usb.c` and the SM7250 DWC3 / Type-C PHY setup against remaining USB gaps (suspend/resume, SuperSpeed, usbmuxd/composite gadget, OTG/host mode for USB-C audio/HID/storage) and implement prioritized items cleanly.

## Steps

1. Inspect SM7250 DWC3 power domain (GDSC), GCC USB30 clocks/resets, QUSB2 PHY init, and `sweet_usb.c:147-165` to power on DWC3 cleanly when ABL left it off (flashed/cold boot).
2. Verify flashed/normal boot (`fastboot reboot`) enumerates `Sweet iOS (USB Ethernet)` with non-zero `kern.sweet_usb_irqs` and working `192.168.7.2` SSH/UDP.
3. Implement `kern.sweet_usb_reattach` sysctl (write `1` to soft-disconnect, reset endpoints, wait ~200 ms, re-assert `RunStop`, log `DSTS` before/after) and `kern.sweet_usb_state` readback; verify remotely over Wi-Fi.
4. Audit missing USB features (host suspend/resume, SuperSpeed, composite/usbmuxd, USB-C DRD host mode for audio/HID/storage) and either implement or split follow-up tasks as appropriate.

## Done when

- Normal/flashed boots (`fastboot reboot` or cold boot) bring up `Sweet iOS (USB Ethernet)` (`192.168.7.2`) automatically without needing fastboot RAM-boot.
- `sctl kern.sweet_usb_reattach 1` over Wi-Fi cleanly forces host re-enumeration of `ue0` (`192.168.7.2`) without kernel panic, TX hang, or physical replug.
- `kern.sweet_usb_state` (or `pa snap`) exposes DWC3 link state and disconnect reason so silent dropouts are immediately diagnosable.
- Missing USB features are audited with concrete implementation or scoped follow-up tasks.

## Stop and report if

- Toggling `DCTL.RunStop` wedges the SM7250 QUSB2/QMP PHY or requires a full DWC3 controller soft-reset + PHY re-init.
- Host-mode (DRD) work conflicts with `PWR-04` Type-C / PD VBUS control.

## Result log

- **2026-12-08:** Task filed after USB (`192.168.7.2`) dropped silently at 16:33 (`resets=0`, `rearms=0`, `stuck=0`, absent from Windows `usbipd list` even after hub restarts) while phone remained healthy on Wi-Fi.
- 2026-12-09 09:24 SYS-08/gemini [rsys08b (8CA1BDE7)]: merged to main: Phase 1 cold-boot DWC3/GCC/femto-PHY power-on (PM8150 L5A/L12A/L2A via sweet_rpmh, USB30_PRIM GDSC, master/mock-utmi/phy-aux RCGs + 8 CBCRs, GCC_QUSB2PHY_PRIM_BCR 0x12000, QSCRATCH UTMI clock select, core+PHY reset, GCTL/GUSB2PHYCFG device-mode init; verified via rsys08b-cold sweetusb=3 GDSC 0x5022f001->0xf822f000 in 10 us, cold=1 cfg=1 alt=1 up=1 spd=HS lnk=U0/L0); Phase 2 remote soft-reattach kern.sweet_usb_reattach (1=RunStop+CSFTRST+EP0, 2=+hsphy, 3=+BCR) and diagnostics kern.sweet_usb_state + DEVTEN suspend/resume/erratic tracking (verified modes 1 & 2 over Wi-Fi 192.168.0.238 with clean re-enumeration on 192.168.7.2, reatt=2 rearm=2 stuck=0); normal rsys08b (sweetusb=2) verified (metal all on hm, panic 0, Wi-Fi 0% loss, display awake, batt 4427mV +74mA). Phase 3 audit: HS suspend/resume/erratic events now tracked; remaining large features scoped for future tasks: (a) USB 3.x SuperSpeed (needs QMP SS PHY + Type-C lane orientation from PM7250B), (b) composite/usbmuxd/Lockdown/AFC gadget (needs multi-interface descriptors + userspace usbmuxd bridge), (c) USB-C DRD/OTG host mode for audio/HID/storage (needs xHCI host controller + PM7250B VBUS source control coordinated with PWR-04).
