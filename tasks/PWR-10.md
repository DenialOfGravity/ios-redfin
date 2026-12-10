# PWR-10: PM7250B BCL active voltage/current throttling hook into sweet_cpufreq

| | |
|---|---|
| State | done |
| Owner | PWR-10/pi |
| Branch | `task/PWR-10` (worktree `~/wt/PWR-10`) |
| Priority | Tier 3 |
| Value / complexity | 3/5 / 2/5 |
| Phone use | light |
| Owner needed | no |
| Depends on | PWR-08 (done) |
| Related | PWR-08, PWR-09 |
| Kernel changes | commits on `task/PWR-10` in `xnu/src` (`sweet_cpufreq.c`, `SweetBattery.cpp` / `sweet_spmi.c`) |

## Problem

`PWR-08` exposed live PM7250B BCL (`SID 2, 0x1d00`) voltage/current/IRQ telemetry in `kern.sweet_chg_state` (`bcl=en:80,irq:10,v:...,i:...`), but nothing acts on it. On an aging battery or at low SoC (<15%) under peak CPU+GPU+modem load, transient voltage sag can trigger hardware UVLO/brownout resets if prime/gold cores stay uncapped.

## Goal

Wire PM7250B BCL trip state (low-voltage / high-current latches + vbat threshold) into `sweet_cpufreq` (and GPU cap if appropriate) behind `kern.sweet_bcl_throttle` (default on once verified):
- Poll or handle BCL level 0/1/2 trip states cleanly without SPMI storms.
- Apply proportional prime/gold frequency caps with hysteresis and clear logging/sysctl counters (`kern.sweet_bcl_state`) when BCL trips, and immediately release caps when battery voltage/current recovers.
- Never throttle during normal healthy battery operation (`fpsbench` v4 shows 0 regression and 0 spurious trips).

## Steps

1. Audit PM7250B BCL register definitions (`0x1d00`: `IBAT_HIGH`, `VBAT_LOW`, `LVL0/1/2` thresholds & status) and `sweet_cpufreq.c` thermal/LMh capping hooks.
2. Implement hysteresis-based BCL frequency capping in `sweet_cpufreq.c` behind `kern.sweet_bcl_throttle` (with a safe synthetic test trigger via sysctl to verify cap apply/release without draining the phone).
3. Verify on-device: synthetic trip caps & releases prime/gold cleanly, zero false triggers under `fpsbench` v4 / heavy load at healthy SoC, 10-min clean smoke, merge to `main`.

## Done when

- Active BCL throttling wired behind `kern.sweet_bcl_throttle=1`, verified via synthetic trip + zero false trips under load, 10-min smoke passed, merged to `main`.

## Stop and report if

- PM7250B BCL registers trigger spurious false-positive trips at healthy battery voltage (>3.8 V).

## Result log
- 2026-12-10 09:46 PWR-10/pi [rtr-0046 (32F582F7)]: starting: PM7250B BCL active CPU frequency throttling hook (kern.sweet_bcl_throttle) in sweet_cpufreq.c + sweet_charger.c
- 2026-12-10 09:58 PWR-10/pi [rtr-0047 (D63E98B6)]: merged: task/PWR-10 (0462fbb8, doc update) into main. Wired PM7250B BCL (SID 2, 0x1d00) 1 Hz monitoring in sweet_charger.c into orthogonal bcl_cap_khz ceiling in sweet_cpufreq.c (min of thermal & BCL caps, immediate governor kick). Levels: L1 (<3400 mV or >4500 mA discharge) -> 0/1800/1800 MHz, L2 (<3200 mV or >5500 mA) -> 1500/1200/1200 MHz, 3-tick recovery hysteresis; gated behind kern.sweet_bcl_throttle=1 (default, boot-arg sweetbcl), synthetic test kern.sweet_bcl_test 0..2, RO status kern.sweet_bcl_state. Verified on rtr-0047 (kern.uuid D63E98B6): 624.9 s clean smoke (0 panics, 0 stalls, 0 spurious trips at 4434 mV, temp 43.1 C); 8-core 100% spin capped cleanly at silver 5=1363 MHz under L2 and boosted immediately back to 8=1804 MHz on release; display/touch/Wi-Fi HTTPS 200/cellular link state 2 OK. Left on phone: none.
