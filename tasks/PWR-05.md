# PWR-05: Wireless and reverse charging research

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/PWR-05` (worktree `~/wt/PWR-05`) |
| Priority | tier 4 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 1/5 / 4/5 |
| Estimate | 1 (research) agent-days |
| Phone use | none |
| Owner needed | no |
| Depends on | PWR-04 |
| Overlaps (coordinate) | none |
| Kernel changes | commits on `task/PWR-05` in `xnu/src` |

## Read
- claude/redfin-inventory-2026-11-16.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Pixel 5 has Qi wireless charging and reverse 'Battery Share' (IDT P9382-type receiver/transmitter on I2C). Never tried.

## Goal
Report: chip, bus, what basic Qi receive needs (often works autonomously once the charger path accepts the wireless input), what iOS needs to show it.

## Steps
1. Stock devicetree + vendor driver names (PF/Stock) for the wireless chip.
2. Report only.

## Done when
Report.

## Result log

- **2026-12-09 (report complete, AOSP `lito-redfin-wcharger.dtsi` + `lito-redfin-usb.dtsi`):**
  - **Confirmed: Pixel 5 (`redfin`) supports BOTH Qi wireless charging (RX) AND reverse wireless charging ("Battery Share" / rTx).**
  - **Chip & bus:** **IDT/Renesas P9382** (`compatible = "idt,p9382"`, driver `drivers/power/supply/google/p9221_charger.c`) on **`qupv3_se9_i2c`**, I2C address **`0x3b`**.
  - **Qi RX (receive) hardware:**
    - `TLMM gpio99` (`QI_EN_L`, active-low; `output-low` enables RX)
    - `TLMM gpio98` (`QI_1V8_PG` / `idt,irq_det_gpio`, input — asserts when coil is powered on a Qi pad)
    - `TLMM gpio100` (`QI_INT_ODL` / `idt,irq_gpio`, pull-up — P9382 I2C interrupt)
    - Power path feeds **PM7250B DCIN** (SPMI SID 2 peripheral `0x1400` `DCIN`, separate from `0x1300` `USBIN`).
  - **Reverse wireless charging ("Battery Share" / rTx) hardware:**
    - `PM8150 gpio8` (`EN_OTG_5000` / `idt,gpio_ben`, active-high) enables the external `ext_boost` (`regulator-tps`, 5 V / 7 V) boost converter.
    - `TLMM gpio90` (`QI_5V_LD_SW_ON` / `idt,gpio_switch`, active-high) routes the **7 V** `rtx_7v` boost output to the P9382 coil for reverse TX (`TLMM gpio93` routes the 5 V output to USB-C OTG).
    - `idt,tx_id_phone_type = 1` (phone TX ID for Qi/Pixel Buds accessories).
  - **What basic Qi RX needs in XNU / iOS:**
    1. Keep `TLMM gpio99` (`QI_EN_L`) low and `PM7250B DCIN` (`0x1440`) unsuspended — P9382's internal MCU handles autonomous 5 W Qi BPP receive without I2C traffic.
    2. In `SweetBattery.cpp` & `sweet_charger.c`: check **DCIN online (`2:1410` bit 4)** alongside `USBIN` (`2:1310` bit 4) for `ExternalConnected`, and set `AdapterDetails.IsWireless = kOSBooleanTrue` + `Description = "Wireless"` so iOS displays wireless charging properly.
    3. Fast 12 W Qi EPP (`google,epp_rp_value = 0x18`) and Battery Share (rTx) require a full I2C driver on `qupv3_se9_i2c` (`0x3b`) porting `p9221_charger.c` (plus `ext_boost` GPIO8 + GPIO90 control).
- 2026-12-09 11:41 PWR-07/gemini [rsys10b-cold (4CDD48C0)]: Report complete: Pixel 5 supports both Qi RX and Battery Share reverse TX via IDT P9382 on qupv3_se9_i2c (0x3b), GPIOs 99/98/100 (RX) + PM8150 GPIO8 & TLMM GPIO90 (7V rTx), feeding PM7250B DCIN (2:1400).
