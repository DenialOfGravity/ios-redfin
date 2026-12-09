# SYS-10: USB 3.0 cold-boot QMP PHY, RX ring throughput, and USB roadmap

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-10` (worktree `~/wt/SYS-10`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (cold-boot 5 Gbps USB 3.0 + RX ring + concrete hardware roadmap for remaining USB gaps) / 3/5 |
| Phone use | medium (RAM-boot `sweetusb=3` cold-boot SS test + RX ring A/B) |
| Owner needed | no (physical flashed-boot / accessory checks tracked separately) |
| Depends on | SYS-08, SYS-09 |
| Related | PWR-04 |
| Kernel changes | commits on `task/SYS-10` in `xnu/src` (`xnu/src/bsd/dev/sweet_usb.c`, `xnu/src/bsd/dev/sweet_rpmh.c`) |

## Problem

1. **Cold-boot USB 3.0 fallback:** After `SYS-08` and `SYS-09`, fastboot boots enumerate at 5 Gbps USB 3.0 SuperSpeed (reusing ABL's QMP SS PHY setup), while cold/flashed boots fell back to 480 Mbps USB 2.0 HS via `QSCRATCH` UTMI clock routing.
2. **Single-TRB RX bottleneck:** `ue0` (`sweet_usb.c`) armed only 1 RX TRB at a time (`UD_TRB_RX`), stalling host->phone bulk OUT between every Ethernet frame until `ud_thread` re-issued `DEPCMD_STARTTRANSFER`.
3. **Unscoped remaining USB features:** Needed hardware-grounded design & exploration (from Pixel 5 `lito-redfin` AOSP DTS + live phone registers) for:
   - **Apple `usbmuxd` / Lockdown / AFC** — strictly without enumerating as a native iPhone (`05ac:12a8`) that could hijack or interfere with the `1209:0001` debug USB Ethernet link.
   - **USB-PD 9 V / 18–20 W charging** (`pm7250b_pdphy`).
   - **USB-C Host / OTG mode** (DWC3 DRD + xHCI + `ext_boost` VBUS).

## Goal

1. Implement **cold-boot SM7250 QMP USB3-DP combo PHY init** (`ssphy@88e8000`, 146-entry table from `lito-usb.dtsi` + `qcom,lito-qmp-usb3.h`, `ldoa9` 1.2 V, `GCC_USB3_PHY_PRIM_BCR`/`GCC_USB3_DP_PHY_PRIM_BCR`, and PM7250B `TYPEC_MISC_STATUS` `0x150b` CC1/CC2 lane orientation), with automatic fallback to HS UTMI clock if QMP init ever times out.
2. Implement a **16-slot RX TRB ring** (`kern.sweet_usb_rxring=1`, Link TRB + `XferInProgress` + `DEPCMD_UPDATETRANSFER`) while keeping the `1209:0001` CDC-ECM debug link intact.
3. Document hardware-verified exploration and architecture for Apple `usbmuxd` (non-interfering), USB-PD 9 V (`pm7250b_pdphy`), and USB-C DRD/OTG host mode (`ext_boost` + xHCI).

## Exploration Findings (Pixel 5 `redfin` Hardware & Architecture)

### 1. Apple `usbmuxd` / Lockdown / AFC (non-interfering design)
- **Constraint:** The phone must **never** enumerate as an Apple USB device (`VID 0x05ac`) by default, so Windows/macOS Apple Mobile Device drivers and host `usbmuxd` never hijack `1209:0001` (`Sweet iOS (USB Ethernet)` / `usbipd` / `pa`).
- **Recommended path (zero USB interference):** Keep USB descriptors pure `1209:0001` CDC-ECM and bridge iOS `usbmuxd` / `lockdownd` over **TCP on `ue0` (`192.168.7.2`)** to a host-side TCP->usbmuxd proxy (no USB VID/PID change, works identically over Wi-Fi or USB).
- **Optional fallback:** If native USB `usbmux` is ever required, gate it behind an opt-in runtime sysctl (`kern.sweet_usb_apple=0` default off) + `kern.sweet_usb_reattach 1` so it is never active at boot.

### 2. USB-PD 9 V / 19.8 W Charging (`pm7250b_pdphy`)
- **Hardware (AOSP `lito-redbull-usb.dtsi` + `lito-redfin-usb.dtsi`):** Pixel 5 uses PM7250B's built-in `pm7250b_pdphy` (SPMI SID 2 `0x1700`), advertising `sink-pdos`: **5 V / 3.0 A (15 W)** and **9 V / 2.2 A (19.8 W)**, and `source-pdos`: **5 V / 900 mA**.
- **Live observation (`rpwr04a`):** SPMI read of `2:1704`/`2:1705` returned `00:00` (not yet exposed/enabled in APPS SPMI).
- **Implementation scope (future task):** (a) Verify `0x0217` APID ownership in SPMI `cnfg` (`0x0c40a700 + 4*apid`), (b) add SPMI IRQ delivery in `sweet_spmi.c` for `0x1700` (`RX_MSG`/`TX_DONE`/`SIG_RX`), (c) add `0x17xx` + `0x1360` (`USBIN_ADAPTER_ALLOW_CFG`) to `sp_write_ok[]`, and (d) add a minimal USB-PD 3.0 Sink Policy Engine (`Source_Capabilities` -> `Request` 9V/2.2A -> `Accept` -> `PS_RDY`).

### 3. USB-C Host / OTG Mode (DRD + xHCI)
- **Hardware (AOSP `lito-redfin-usb.dtsi` + `lito-usb.dtsi`):**
  - DWC3 (`0x0a600000`) is `dr_mode = "drd"` (`GCTL.PRTCAPDIR = 1` enables xHCI Host mode at `0x0a600000`).
  - External 5.1 V / 1.5 A OTG VBUS boost (`ext_boost`, `regulator-tps`) is enabled via **`pm8150_gpios 8`** (1 ms settle) + **`TLMM gpio93`** (`usbc_extsw_en` 5 V path; `TLMM gpio90` is `rtx_extsw_en` 7 V reverse-wireless path).
  - Role detection uses PM7250B `TYPEC_SRC_STATUS` (`0x1508`) / `TYPEC_MISC_STATUS` (`0x150b`).
- **Implementation scope (future task):** PM7250B sink/source role monitor + `ext_boost` VBUS control with overcurrent safety + DWC3 xHCI host driver + IOKit `IOUSBHostController` (HID/audio/mass storage). Requires physical USB-C accessories to validate.

## Result log
- 2026-12-09 11:20 SYS-10/gemini [rsys10b-cold (4CDD48C0)]: merged to main (rsys10b-cold verified, kern.uuid 4CDD48C0-20E5-3087-ABF7-CE469CD1C21F, metal all on hm, panic 0): (1) Cold-boot SM7250 QMP SS PHY init (ssphy@88e8000, 146-reg lito-usb.dtsi table, ldoa9 1.2V, GCC_USB3_PHY_PRIM_BCR/DP_PHY_PRIM_BCR, PM7250B 0x150b CC1/CC2 orientation) brings up 5 Gbps USB 3.0 SuperSpeed in 840 us from a fully collapsed GDSC + reset QMP PHY (speed=5000M, version=3.00, cold=1 cfg=1 alt=1 up=1 spd=SS lnk=U0/L0, with automatic HS UTMI fallback if QMP ever times out). (2) 16-slot RX TRB ring (kern.sweet_usb_rxring=1, Link TRB + XferInProgress + DEPCMD_UPDATETRANSFER) verified with 48,853 RX / 56,772 TX frames, 16 MiB host->phone 1.48s vs 1.57s 1-TRB, and clean live rxring 1<->0<->1 switching via kern.sweet_usb_reattach (reatt=2, stuck=0). (3) Documented hardware-grounded exploration in tasks/SYS-10.md for non-interfering Apple usbmuxd (TCP-over-ue0 proxy), USB-PD 9V/19.8W (pm7250b_pdphy 0x1700), and USB-C DRD/OTG host mode (ext_boost pm8150_gpio8 + TLMM gpio93 + DWC3 xHCI).
