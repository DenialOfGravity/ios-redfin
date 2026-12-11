# PWR-13: System sleep keeps the APSS watchdog armed, so a hang resets into fastboot instead of staying hung

| | |
|---|---|
| State | done |
| Owner | PWR-13/claude |
| Branch | `task/PWR-13` (worktree `~/wt/PWR-13`) |
| Priority | tier 1 of 4 |
| Value / complexity | 4/5 / 1/5 |
| Phone use | light (one boot, smoke test, a few syssleep cycles) |
| Owner needed | no |
| Depends on | nothing |
| Related | PWR-09, PWR-11, RES-03, HK-07 |
| Kernel changes | commits on `task/PWR-13` in `xnu/src` (`osfmk/arm64/cpu.c`, `iokit/Kernel/arm/SweetPlatformExpert.cpp`) |

## Problem

On 2026-12-10 at 13:56 PWR-09's Mode 2 test on `rtr-0057` hung in `reset_vector` (learning power L4). The APSS
watchdog was paused for the sleep, so nothing reset the phone; the agent then died on a quota error and the phone
stayed hung for about 7 hours until the owner pressed the keys.

`sweet_boot_cpu_sleep` (osfmk/arm64/cpu.c) still pauses the watchdog when `kern.sweet_syssleep_poll_ms` is 0
(IRQ-only) or above 5000, and in the armed path it pets only when the loop wakes: with the power key out of
`kern.sweet_syssleep_wake` and no alarm, the loop has no timer and a quiet sleep would bite.

## Goal

The watchdog stays armed through every system sleep: the sleep loop always wakes within the pet interval (4 s),
pets, and sleeps again. A hang anywhere in the sleep path then resets the phone into fastboot within ~30 s
(the shim's design), where `pa boot` can recover it without hands. Remove the pause/resume helpers.

## Steps

1. Cap the loop's timer at the pet interval; drop `sweet_wdt_suspend`/`sweet_wdt_resume`.
2. Build, boot, smoke test (10 min, display/touch, Wi-Fi, cellular).
3. `kern.sweet_syssleep` 1, 2 and 3 with `--temp`, a few `kern.sweet_syssleep_now` cycles each with
   `kern.sweet_syssleep_poll_ms` 200 and 0: no bark or bite, wakes as before. Reboot afterwards (stability L3).

## Done when

- Sleep cycles pass with the watchdog armed in every mode; merged.

## Stop and report if

- A bark or bite during a normal sleep, or any reset.

## Result log
- 2026-12-11 14:04 PWR-13/claude [rpw12a (5B57F542)]: started (claude): task/PWR-13  keeps the WDT armed through syssleep; building
- 2026-12-11 14:21 PWR-13/claude [rtr-0060 (A58D607E)]: verified on rtr-0060 (task/PWR-13 c2670a15, kern.uuid A58D607E): syssleep windows with kern.sweet_syssleep_poll_ms 0 (the old WDT-pause case): mode 2 wake 0x1f 47 sleeps / 47 cluster PC; mode 3 wake 0x1f 47 sleeps, 46 AOSS; mode 3 wake 0xb alarm 60 18 sleeps, 31 AOSS, ~4.2 s each (the new 4 s cap wakes the loop; USB IRQs latched in AOSS end the sleep there); mode 1 wake 0xa 18 sleeps, 32 WFI. Total 130 sleeps, 217 s asleep, wdt_off=0, 0 PSCI errors, 0 panics/barks/resets (uptime continuous), only CRASH CacheDeleteExtension ns 7 (power L7). Smoke at ~10 min: SpringBoard UI 28 targets after pa wake, frames moving, Wi-Fi state 5 joined with 0 disconnects, modem link state 2. poll 200 / wake 0x1f / syssleep 0 restored by hand (not in the manifest). Rebooting rtr-0060 (stability L3), then merge.
- 2026-12-11 14:26 PWR-13/claude [rtr-0060 (A58D607E)]: merged: task/PWR-13 (c2670a15) into main (4461420e). rtr-0060 verified (kern.uuid A58D607E), 130 syssleep cycles in modes 1-3 with poll 0, wdt_off 0, no bark/bite/panic; smoke at 10 min passed (UI, Wi-Fi joined, modem link 2); rebooted onto rtr-0060 after the sleep tests (stability L3), verified 14:25. Not tested on purpose: a forced hang (no rehearsals); RES-03 Mode 3 already showed in-loop pets hold through a 92 s AOSS sleep.
