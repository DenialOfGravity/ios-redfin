# Learnings: power

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn power --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-09 11:50 · PWR-07/gemini · rsys10b-cold (4CDD48C0) · observed
Pixel 5 (redfin) supports BOTH Qi wireless RX and reverse wireless TX (Battery Share) via IDT/Renesas P9382 on qupv3_se9_i2c (0x3b): RX uses TLMM gpio99 (QI_EN_L active-low), gpio98 (1V8_PG), gpio100 (INT) feeding PM7250B DCIN (SID 2 0x1400); rTx uses PM8150 gpio8 (ext_boost enable) + TLMM gpio90 (7V rtx_extsw_en; gpio93 is 5V USB OTG). Basic 5W Qi RX can work autonomously if DCIN 2:1410 is checked in SweetBattery with AdapterDetails.IsWireless=true.
Evidence: AOSP lito-redfin-wcharger.dtsi + lito-redfin-usb.dtsi (PWR-05)

### L2 · 2026-12-09 11:50 · PWR-07/gemini · rsys10b-cold (4CDD48C0) · observed
ApplePPM is NOT needed on Pixel 5: live klog + thermalmonitord oslog show only backboardd (1x) and CommCenter (2x) query ApplePPM at boot with 0 retries/crashes, and thermalmonitord does not poll it. SM7250 PM7250B hardware BCL lives at SPMI SID 2 0x1d00 (bcl-v5: monitor_en 0x1d46, irq_status 0x1d08, vbat 0x1d76, ibat 0x1d86; redfin trips 3200/3100/3000mV & 5500/6000mA).
Evidence: rsys10b-cold klog + thermalmonitord oslog + AOSP pm7250b.dtsi/lito-redbull-thermal.dtsi (PWR-07)
