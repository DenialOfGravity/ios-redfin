# PWR-11: AP system sleep: relative alarm from sleep entry, no PSCI bounce on pending non-wake SPIs

| | |
|---|---|
| State | done |
| Owner | PWR-11/claude |
| Branch | `task/PWR-11` (worktree `~/wt/PWR-11`) |
| Priority | tier 1 |
| Value / complexity | 4/5 / 2/5 |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Related | PWR-09, RES-03 |
| Kernel changes | commits on `task/PWR-11` in `xnu/src` |

## Problem

Found while verifying PWR-09 Mode 2/3 for RES-03 on rtr-0058 (main 5abdf18e):
- `kern.sweet_syssleep_alarm_s` (and DebugWakeRelative) also set the absolute deadline at write time, so powerd's
  30-45 s sleep notification phase used up the delay and the alarm fired the instant sleep began; the next sleep
  then ran to powerd's calendar wake (92 s instead of 45 s).
- With wake mask 0x3, Mode 3 counted 522506 PSCI AOSS entries in ~140 s asleep: a pending non-wake SPI (priority
  0xA0, masked only by ICC_PMR_EL1 0x80) wakes CPU0 at once from PSCI power-down (the CPU interface and PMR are off),
  nobody services it, so every PSCI attempt bounced.
- A PSCI wake from our own 200 ms poll timer counted as an "empty" wake, so every third iteration fell back to WFI.

## Goal

Relative alarms count from AP sleep entry; no PSCI bounce loop; driver SPI enables untouched (PWR-09 rule).

## Steps

1. `sweet_syssleep_set_alarm_rel()` only stores the delay; sleep entry converts it once into the absolute deadline.
2. Before PSCI, a pending non-wake INTID (HPPIR < 1020, not vtimer/broadcast timer) selects WFI for that iteration.
3. A PSCI wake at/after the poll/alarm deadline is a timer wake, not an empty wake.
4. Stats: `skip=` (PSCI skipped) and `nwk=` (last pending non-wake INTID).

## Done when

- Alarm fires N s after sleep entry; Mode 3 with wake 0x3 shows no bounce (iterations ~poll rate); no panics.

## Stop and report if

- Any hang, watchdog reset or stuck CPU during a syssleep test.

## Result log
- 2026-12-10 21:50 PWR-11/claude [rtr-0059 (4D17DEEE)]: merged: task/PWR-11 (e81f8d00) into main (4d28dda1). rtr-0059 verified (4D17DEEE): rel alarm 40 s fired 40 s after sleep entry (21:45:35 -> 21:46:15) and kept its deadline across USB/WLAN short sleeps; Mode 3 wake 0x3 ~118 s: aoss +102, wfi +800, skip=794, nwk=113 (WCN3990 CE), 0 PSCI err (was 522506 aoss bounces); poll-timer PSCI wakes no longer force WFI (wfi=0 in wake 0x1f run). 10 min smoke: 0 panics, 0 stuck CPUs, clock drift ~0 s; CRASH only CacheDeleteExtension at sleep entry (pre-existing, logged as learning). Follow-ups: deep sleep is WFI-only while a non-wake SPI pends (drain); CacheDeleteExtension kill.
