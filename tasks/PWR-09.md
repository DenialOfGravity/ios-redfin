# PWR-09: System sleep: suspend the AP when powerd asks, wake on power key, alarms and the modem

| | |
|---|---|
| State | done |
| Owner | PWR-09/pi |
| Branch | `task/PWR-09` (worktree `~/wt/PWR-09`) |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (screen-off drain is 282-550 mA against 10-25 mA on stock Android) / 4/5 |
| Phone use | heavy (sleep/wake cycles, one unplugged drain run) |
| Owner needed | One incoming call and one SMS while the phone sleeps; optionally one unplugged screen-off run (30-60 min) for the drain number. |
| Depends on | nothing (builds on PWR-02's RPMh sleep sets and `kern.sweet_idle`) |
| Related | PWR-01, PWR-02, PWR-03, NET-03 (Wi-Fi power save), GPU-12 (GMU slumber), SYS-02 |
| Kernel changes | commits on `task/PWR-09` in `xnu/src` (`iokit/Kernel/arm/SweetPlatformExpert.cpp`, `SweetCPU.cpp`, `osfmk/arm64/cpu.c`, `bsd/dev/sweet_keys.c`) |

## Problem

The AP never sleeps. Nothing in our kernel tells the root domain that the platform can sleep (no
`IOPMSetSleepSupported` answer in `SweetPlatformExpert.cpp`), so powerd's idle sleep after the screen goes off
never happens: every core keeps running its timers and interrupts with the screen off.

- PWR-03 measured screen-off drain at 550 mA (`rpwr02`) and 282 mA with every idle option stacked
  (`kern.sweet_idle=5`, `kern.sweet_rpmh_sw=3`, `kern.sweet_wlan_ps=1`). Stock Android on the same phone: 10-25 mA.
- Top wakers in PWR-03: the broadcast timer (INTID 40, ~120/s), `_sweet_wlan_thread` (22-36/s), IPIs and vtimer.

## Reference implementations

- **hakios-xnu-kernel `8637bd1a`** ("sleep: the system sleeps", `syssleep=1`, 2026-12-03). XNU-native suspend seen on
  their SM7325 phone: seven 60 s sleeps in a row, SSH and all cores back each time, the clock within 1 s of the host's.
  - The other CPUs go down through `cpu_sleep_token` / PSCI CPU_OFF.
  - The boot CPU waits last in WFI with only its virtual timer above the priority mask. It checks the power key and the
    alarm ten times a second, feeds the watchdog, and comes back through `arm_init_cpu()` (as Apple's `test_sleep_in_vm` does).
  - `mach_absolute_time` stops across the sleep; the calendar comes from the counter.
  - Their bugs to avoid:
    - Disabling every driver's shared interrupt in the distributor left storage, screen and touch dead after waking,
      and the phone reset seconds later.
    - A restarted CPU waits for ever unless its GIC CPU interface is set up again.
    - The timer interrupt must be acknowledged inside the sleep loop.
    - The IOCPU state must be set before registration, or the root domain refuses sleep.
    - `ml_cpu_init_completed()` is required before sleep is allowed.
  - Files: `arch/arm64/kernel/psci_smp.c`, `drivers/iokit/GenericARMPE.cpp`, `arch/arm64/kernel/gic_v3_irq.c`,
    `drivers/board/buttons.c`, `darwin/userland/pm_test.c`.
- **pixel3-ios** (andyleenz, patches 0210-0213, README "battery life"): CPU and cluster collapse alone stalled near
  200 mA because the AOP never reached system sleep (AOSD/CXSD 0). Plan for the AOSS side (all subsystem votes down,
  PWR-02's sleep sets) after the AP side works.

## Goal

A switch (`kern.sweet_syssleep`, boot-arg `sweetsyssleep`; off until verified, then on in the same merge) that lets
powerd's idle sleep suspend the AP:
- Secondary CPUs off through PSCI.
- The boot CPU in WFI with only the wake sources armed.
- Wake on the power key, powerd's scheduled wakes (alarms, timers), and the modem (incoming calls and SMS must still
  ring), and optionally Wi-Fi.

## Steps

1. Read hakios `8637bd1a` and XNU's own sleep path (`IOPMrootDomain`, `PE_cpu_*`, `arm_init_cpu`, `test_sleep_in_vm`)
   and map them onto `SweetPlatformExpert.cpp`, `SweetCPU.cpp`, `cpu.c` (the existing `kern.sweet_idle` PSCI path and
   broadcast timer) and `sweet_keys.c`.
2. Before changing anything, record what powerd asks today: its sleep requests, the assertions holding the system awake,
   and why the root domain refuses (oslog `powerd`, root domain state).
3. Implement behind the switch.
   - Wake sources:
     - the power key (SPMI PON)
     - powerd's wake time
     - the modem's interrupts (IPCC/SMP2P/QMI)
     - Wi-Fi if needed
   - Leave the drivers' shared interrupts enabled.
   - Re-init the GIC CPU interface and timers on wake.
4. Test with the switch on:
   - 10 `pa sleep`/`pa wake` cycles, then real idle sleeps after the screen goes off.
   - Check SSH, all 8 CPUs, display, touch, Wi-Fi and cellular after each wake.
   - Clock drift against the host.
5. Owner: one incoming call and one SMS while the phone sleeps.
6. Measure drain with `tools-claude/pwr-drain.sh` against PWR-03's numbers. If it plateaus near 200 mA, go after the
   AOSS votes next.

## Done when

- The phone sleeps after screen-off idle and wakes on the power key, an alarm, and an incoming call or SMS.
- At least 10 cycles with no panic, reset or new CRASH lines.
- Screen-off drain measured clearly below PWR-03's 282 mA.
- Switch default on; merged.

## Stop and report if

- A call or SMS is missed while asleep.
- A watchdog bark or bite, or any reset.
- A peripheral (UFS, display, touch, modem) does not come back after a wake.

## Result log
- 2026-12-10 14:02 PWR-09/pi [rtr-0057 (C0D7BE00)]: task/PWR-09 @ e2af32e5 (built ok, kern.sweet_syssleep default 0): found and fixed IOPMrootDomain 49.7-day idle timer overflow under XNU_TARGET_OS_OSX, implemented full AP system sleep (CPUs 1-7 PSCI CPU_OFF, CPU0 WFI/PSCI cluster/AOSS, GIC priority-masking + CPU0 wake SPI routing without disabling GICD_ISENABLER, HAS_CONTINUOUS_HWCLOCK, broadcast-timer resync, PMSettingController alarms, lock-free power-key poll). Verified Mode 1 (WFI) on rtr-0057 (c97533d9): 54 consecutive sleep/wake cycles, 57.1s asleep, 0 panics/barks/CPU errors, 0s clock drift, wakes verified on alarm(1)+USB(12)+WLAN(41), all 8 CPUs/Wi-Fi state 5/modem link 2/display/SEN-05 intact. Mode 2 (PSCI Cluster) hit reset_vector whitelist hang with WDT paused (phone needs physical Power+Vol-Down fastboot reset); fix (whitelist + dc cvac ctx + WDT kept armed during poll) committed & built at e2af32e5, ready to boot and verify Mode 2/3 + drain + deferred owner call/SMS wake test.
- 2026-12-10 15:32 WAVE2-INT/antigravity [rtr-0057 (C0D7BE00)]: merged: task/PWR-09 (e2af32e5) into main (475e8f68) with kern.sweet_syssleep default 0; Mode 1 (WFI) verified 54/54 cycles on rtr-0057; post-reset Mode 2/3, drain, incoming call/SMS wake, and default-on flip spun off to RES-03
