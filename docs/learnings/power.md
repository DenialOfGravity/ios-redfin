# Learnings: power

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn power --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-09 11:50 · PWR-07/gemini · rsys10b-cold (4CDD48C0) · observed
Pixel 5 (redfin) supports BOTH Qi wireless RX and reverse wireless TX (Battery Share) via IDT/Renesas P9382 on qupv3_se9_i2c (0x3b): RX uses TLMM gpio99 (QI_EN_L active-low), gpio98 (1V8_PG), gpio100 (INT) feeding PM7250B DCIN (SID 2 0x1400); rTx uses PM8150 gpio8 (ext_boost enable) + TLMM gpio90 (7V rtx_extsw_en; gpio93 is 5V USB OTG). Basic 5W Qi RX can work autonomously if DCIN 2:1410 is checked in SweetBattery with AdapterDetails.IsWireless=true.
Evidence: AOSP lito-redfin-wcharger.dtsi + lito-redfin-usb.dtsi (PWR-05)

### L2 · 2026-12-09 11:50 · PWR-07/gemini · rsys10b-cold (4CDD48C0) · observed
ApplePPM is NOT needed on Pixel 5: live klog + thermalmonitord oslog show only backboardd (1x) and CommCenter (2x) query ApplePPM at boot with 0 retries/crashes, and thermalmonitord does not poll it. SM7250 PM7250B hardware BCL lives at SPMI SID 2 0x1d00 (bcl-v5: monitor_en 0x1d46, irq_status 0x1d08, vbat 0x1d76, ibat 0x1d86; redfin trips 3200/3100/3000mV & 5500/6000mA).
Evidence: rsys10b-cold klog + thermalmonitord oslog + AOSP pm7250b.dtsi/lito-redbull-thermal.dtsi (PWR-07)

### L3 · 2026-12-10 14:02 · PWR-09/pi · rtr-0057 (C0D7BE00) · observed
iOS powerd requests idle sleep via IOPMrootDomain::setAggressiveness(kPMMinutesToSleep, 0x7fffffff) + System Idle Milliseconds=3000; because SWEET builds with XNU_TARGET_OS_OSX && !DISPLAY_WRANGLER_PRESENT, stock IOPMrootDomain took the macOS-headless path and overflowed (0x7fffffff - inactive_min)*60000 to 4292567296 ms (49.7 days), preventing idle sleep entirely until guarded with defined(SWEET)
Evidence: live kernel oslog PMRD on rtr-0055 (4292567296 ms) vs rtr-0057 (3000 ms) after IOPMrootDomain.cpp fix

### L4 · 2026-12-10 14:02 · PWR-09/pi · rtr-0057 (C0D7BE00) · observed
osfmk/arm64/start.s reset_vector strictly whitelists cpu_reset_handler against only resume_idle_cpu and start_cpu (jumping to Lskip_cpu_reset_handler: b . on anything else); any custom PSCI CPU_SUSPEND resume entry must be added to that whitelist, and the APSS WDT (0x17c10000) should stay armed and petted in the sleep poll loop whenever poll_ms<=5000 so a resume hang still auto-recovers to fastboot
Evidence: rtr-0057 Mode 2 PSCI Cluster PC hang at reset_vector whitelist with WDT paused; fixed in task/PWR-09 commit e2af32e5
- confirmed 2026-12-10 21:26 by RES-03/mcp on rtr-0058 (2C04C766)

### L5 · 2026-12-10 14:02 · PWR-09/pi · rtr-0057 (C0D7BE00) · observed
On SWEET (SM7250), sweet_spi_attach() routes SPIs to whichever CPU ran the driver init thread; before system sleep powers off CPUs 1..7 via PSCI CPU_OFF, wake SPIs (IPCC 261, USB DWC3 272, WCN3990 CE RX, broadcast timer 40) must be routed to CPU 0 (GICD_IROUTER=0) and raised to priority 0x40 with ICC_PMR_EL1=0x80 (leaving GICD_ISENABLER untouched), and sweet_bc_off must be resynced after cpu_timebase_init(FALSE) shifts rtclock_base_abstime
Evidence: rtr-0057 Mode 1 WFI passed 54 consecutive sleep/wake cycles (57.1s asleep, 378 PSCI secondary CPU off/on, 0 errors, 0s clock drift, all 8 CPUs + Wi-Fi/modem/display/SEN-05 intact)

### L6 · 2026-12-10 21:49 · PWR-11/mcp · rtr-0059 (4D17DEEE) · observed
SM7250 GICv3: ICC_PMR_EL1 masking keeps non-wake SPIs from waking WFI, but NOT from waking CPU0 out of PSCI CPU_SUSPEND power-down (CPU interface/PMR are off; the GIC wakes the PE for any enabled pending interrupt). An unserviced non-wake SPI then bounces PSCI thousands of times a second. ICC_HPPIR1_EL1 still reports the PMR-masked pending INTID, so check it before PSCI and use WFI while one is pending (PWR-11). Dark wakes from powerd WakeByCalendarDate keep the screen off and powerd re-sleeps within ~15-80 ms of kernel time, too fast for a userland watcher; plan test exits around a later wake.
Evidence: rtr-0058 Mode 3 wake 0x3: psci aoss 522506 in ~140 s; rtr-0059 (PWR-11 e81f8d00) same test: 102 aoss + 800 wfi, skip=794, nwk=113 (WCN3990 CE), 0 errors

### L7 · 2026-12-10 21:49 · PWR-11/mcp · rtr-0059 (4D17DEEE) · observed
Every syssleep entry so far kills CacheDeleteExtension (sig 9, ns 7 code 3 extension check-in timeout) right as powerd starts the sleep; harmless so far but a candidate for a launchd/extension timer that keeps counting across AP sleep.
Evidence: rtr-0058 CRASH CacheDeleteExten[578] at 364 s (Mode 3 run), rtr-0059 CacheDeleteExten[669] at 233 s (Mode 3 run)

### L8 · 2026-12-11 14:21 · PWR-13/claude · rtr-0060 (A58D607E) · inferred
With USB (0x8) in kern.sweet_syssleep_wake and poll 0, AOSS sleeps end at the next loop timer wake (PWR-13 caps it at 4 s) as a USB wake: host USB traffic does not seem to wake CPU0 out of AOSS by itself, the IRQ is found pending at the timer wake.
Evidence: rtr-0060 mode 3 wake 0xb poll 0 alarm 60: 18 sleeps averaging ~3.9 s, last_ms 4206, usb wakes +17 (RES-03 Run B pre-PWR-13 with no loop timer slept 92 s)

### L9 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
Thermal/power 'w' commands (w cap N|auto, w stat, w table, w gov ...) reach sweet_power_cmd only through the poke path: pa poke "w cap 2". echo 'w cap 1' | nc -u 127.0.0.1 5141 inside pa sh did nothing (no SWEET POWER / SWEET THERMAL line). w cap N forces level N (0-4 since GPU-30), w cap auto hands back to the sensors.
Evidence: GPU-30 2026-12-12: final_smoke.sh nc attempts at ~00:02 (uptime ~790 s) left no thermal lines in klog-1797029344; pa poke at 00:18 logged 'SWEET THERMAL: level 0 -> 1 (..., forced)' and 'SWEET POWER: thermal level 1 (forced)' for each level

### L10 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
To verify CPU thermal caps under load: background CPU load (8x dd if=/dev/zero) runs on the silver cores only (gold/prime busy 1-2 %), so it tests silver caps alone; load gold/prime with UI work (home-page swipes via pa run --class screen). Read the 5 s SWEET GOV lines (per-frequency residency, highest row used, 'capped N') for gold/prime and SWEET CPUFREQ 'silver I=MHz' for silver. Cosmetic: L4 logs 'gold 0 prime 0' (lowest row = 1 kHz / 1000), and the GPU cap is logged but applied only with boot-arg sweettcap bit 1 (off by default).
Evidence: GPU-30 2026-12-12 rgpu30a: per-level max gold/prime 2208/2400 (L0), 2092/2188 (L1 cap 2100/2200), 1728/1766 (L2 1800), 1094/1094 (L3 1200), 652/806 (L4); silver 1363 (L3 cap 1500), 902 (L4 cap 1000); table in tasks/GPU-30.md

### L11 · 2026-12-14 11:19 · PWR-14/antigravity · rtr-0071 (F5BFA842) · observed
IOPMrootDomain must guard idle system sleep on sweet_display_off != 0 (and SweetFramebuffer must notify IOPMrootDomain on display on/off); otherwise unplug/wake leaves DesiredPowerState=2 stuck while display is ON and bounces AP sleep 4x/s. Also shared IPCC INTID 261 carries both MPSS (2) and LPASS/ADSP (3), so sweet_boot_cpu_sleep masks LPASS via IPCC_DISABLE on entry and re-enables/wakes ADSP on resume (PWR-14).
Evidence: pwr-offchg-20261214-1032.log + rtr-0071 syssleep=3 test (ipcc wakes 505 -> 0, display-on sleeps 616 -> 0)
