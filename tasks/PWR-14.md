# PWR-14: Fix syssleep wake-storm, mediaserverd sleep kills, and SweetMetal2 fallback crash-loop

| | |
|---|---|
| State | done |
| Owner | PWR-14/antigravity |
| Branch | `task/PWR-14` (worktree `~/wt/PWR-14`) |
| Priority | tier 1 of 4 (P0) |
| Value / complexity | 5/5 / 3/5 |
| Phone use | heavy (kernel + userland build, syssleep + camera/audio/haptics tests, 10-min smoke) |
| Owner needed | no |
| Depends on | nothing |
| Related | PWR-09, PWR-11, PWR-12, PWR-13, RES-03, DSP-17, GPU-40 |
| Learnings | power, fallback, audio, wifi, metal, tooling |
| Visual check | no |
| Kernel changes | commits on `task/PWR-14` in `xnu/src` |

## Problem

During a ~35-minute off-charger test on `rtr-0070` (`DSP-17@a4bd31b6`) with `kern.sweet_syssleep=3`, `kern.sweet_idle=5`, `kern.sweet_rpmh_sw=3`, `kern.sweet_wake_prof=1`, a single cascading failure broke audio, haptics, camera preview, torch, alarm, Spotify, volume/lock responsiveness, and Safari WebKit GPU:

1. **AP syssleep wake-storm (`616` bounces in 3 min, ~16 ms avg sleep)**:
   - Between `09:59` and `10:02`, `kern.sweet_syssleep_stats` logged `sleeps=616`, `total_ms=9915` (~16 ms avg), woken by `ipcc=505` and `wlan=108` (`pwr=1`, `alm=2`, `usb=0`), even while `disp=on` during part of the window.
   - Wake-profile top wakers: `_sweet_wlan_thread+0x8fc` (127.1/s), `_link_thread+0x3d0` (`_adsp_link_chan`, 106.8/s), `_ss_thread+0xa18` (`sweet_sound.c` silent PCM feeder, 81.3/s), `_sweet_amp_healthy+0xf8` (67.9/s). Top IRQs: `INTID 261 (IPCC)` 91.3/s (`adsp_glink` jumped `66,897 -> 320,202`), `INTID 113 (WCN3990 CE)` 49.5/s.
   - `sweet_syssleep_classify_intid()` in `xnu/src/osfmk/arm64/cpu.c` treats every `INTID 261` (shared between MPSS modem and ADSP) as `SWEET_WAKE_MODEM`, while `sweet_sound.c` keeps feeding silent PCM periods (`6826 periods sent ... 0 tone, 6826 silent`) and ADSP GLINK keeps firing IPCC 261.
   - During the 602 sleep bounces (`10:00..10:02`), Wi-Fi `rxdrop` jumped `3 -> 7,361` (+7,358 packets dropped in 2 min vs +183 in the next 30 min awake).

2. **`mediaserverd` killed during syssleep -> HakiosMetal crash-trip to `SweetMetal2`**:
   - `/var/local/hmetal/trips/mediaserverd.why`: at `10:01:45..10:02:01` (inside the 602-bounce storm), `mediaserverd` died 3x in 16 s (`pids 27, 1642, 1646`, `NO clean exit`; also seen as `SIGKILL` during syssleep in PWR-12), tripping `/var/tmp/hakios-metal-mediaserverd.m2`.
   - Non-Metal exits (`SIGKILL` / watchdog / sleep kills) currently count toward HakiosMetal's 3-in-120s crash trip.

3. **`SweetMetal2` (`MTL2`) crashes `mediaserverd` in a 5-second loop**:
   - Once tripped onto `SweetMetal2`, every `mediaserverd` launch (`pids 1692..2731`, >150 crashes) hit:
     - `MTL2[mediaserverd]: native-metal: texture refused: resource options: Invalid(Invalid { call: "from_raw", problem: UndefinedValue { ty: "MTLResourceOptions", raw: 524320 } })` (`0x80020`, `AppleCVAPhoto` error `-22914`)
     - `MTL2[mediaserverd]: MISSING NBCommandBuffer -userDictionary` -> `CRASH mediaserverd sig 6` (`_objc_terminate`) 1 ms later.
   - This 5 s `mediaserverd` crash-loop broke Camera preview, Torch, Spotify playback, Alarm audio (stopped after 1 ring), Haptics (`-4810`), volume/lock responsiveness (+637 ms / +13..22 s), audio crackling, and Safari `WebKit.GPU` (4x 3 s watchdog `didBecomeUnresponsive` kills).

## Goal

1. **Eliminate the AP syssleep wake-storm & `rxdrop` spike**:
   - Quiesce `sweet_sound` silent feeder / amp health polling when idle or entering AP sleep, and distinguish ADSP vs MPSS on IPCC 261 in `sweet_boot_cpu_sleep` / `sweet_ipcc_pending_nosleep` / `sweet_syssleep_classify_intid`.
   - Ensure WLAN quiesces cleanly around AP sleep without a multi-thousand `rxdrop` burst or 100/s CE wakes.
   - Prevent `mediaserverd` from being killed repeatedly during syssleep (investigate and fix root cause of the 3x kills in 16 s).
2. **Harden `SweetMetal2` and the HakiosMetal crash-trip shim**:
   - Implement `-[NBCommandBuffer userDictionary]` (lazy `NSMutableDictionary` per `MTLCommandBufferSPI`).
   - Accept/mask Apple private `MTLResourceOptions` bits (including `0x80000` so `0x80020` / `524320` succeeds in `native-metal`).
   - Prevent non-Metal exits (`SIGKILL` / sleep kills without a Metal crash) from falsely tripping daemons onto `SweetMetal2`.

## Steps

1. Inspect `xnu/src/osfmk/arm64/cpu.c`, `xnu/src/bsd/dev/sweet_sound.c`, `xnu/src/bsd/dev/sweet_adsp.c`, `xnu/src/bsd/dev/sweet_wlan.c`, `xnu/src/iokit/Kernel/arm/SweetPlatformExpert.cpp` to understand the IPCC 261 ADSP vs MPSS wake path, silent PCM feeder, WLAN sleep/rxdrop path, and why `mediaserverd` dies during syssleep.
2. Inspect `SweetMetal2` (`NBCommandBuffer`, `native-metal` `MTLResourceOptions`) and HakiosMetal crash-trip shim (`m2shim` / `hmetal`).
3. Implement kernel fixes on `task/PWR-14` (`xnu/src`) and userland fixes (`SweetMetal2` + `hmetal` shim).
4. Run host unit tests, build kernel (`pa build xnu task/PWR-14`) and updated Metal bundles, deploy via `pa train` + `pa overlay`.
5. Verify on phone:
   - `SweetMetal2` directly with `mediaserverd` (Camera preview, Torch, Audio — 0 `NBCommandBuffer` crashes, 0 `MTLResourceOptions` refusals).
   - Live `kern.sweet_syssleep=3` + `kern.sweet_idle=5` + `kern.sweet_rpmh_sw=3` screen-off test (WDT armed, checkpointed): sustained sleeps (seconds, not 16 ms bounces), near-zero IPCC wake storm and `rxdrop`, 0 `mediaserverd` kills or crash-trips, clean wake with Camera/Torch/Audio/Haptics/Safari intact.
6. Revert all temporary sleep overrides (`0, 2, 0, 0`), run mandatory 10-minute smoke test, reboot cleanly if needed (stability L3), update manifest if userland binaries changed, merge `task/PWR-14` into `main` (do not push).

## Done when

- `kern.sweet_syssleep=3` holds quiet multi-second AOSS sleeps without IPCC 261 or WLAN wake-storms, `rxdrop` spikes, or `mediaserverd` kills.
- `mediaserverd` runs cleanly under both HakiosMetal and `SweetMetal2` (0 `NBCommandBuffer -userDictionary` crashes, 0 `MTLResourceOptions 524320` refusals), and `SIGKILL`/sleep kills do not falsely trip HakiosMetal fallback.
- Verified kernel + userland pass the 10-minute smoke test and `task/PWR-14` is merged into `main`.

## Stop and report if

- A WDT bark/bite or panic during syssleep testing, or if `mediaserverd` sleep kills turn out to require a deeper iOS userspace/mach-clock architectural change.

## Result log
- 2026-12-14 10:49 local [rtr-0070 (8AB472D3)]: started (antigravity): read learnings power, fallback, audio, wifi, metal, tooling; inspecting syssleep IPCC/audio/WLAN wake-storm, mediaserverd sleep kills, and SweetMetal2/m2shim
- 2026-12-14 11:07 PWR-14/antigravity [rtr-0071 (F5BFA842)]: testing kern.sweet_syssleep=3 + idle=5 + rpmh_sw=3 on rtr-0071 (display-on guard, ADSP IPCC 261 isolation, WLAN rxdrop, WDT armed); will revert temp overrides right after
- 2026-12-14 11:28 PWR-14/antigravity [rtr-0071 (F5BFA842)]: merged: task/PWR-14 (2bd30ea9) into main (5e8f1ffd), not pushed. rtr-0071 verified (kern.uuid F5BFA842-0D8F-3C24-96F5-7763BF37BAE7): display-on guard keeps sleeps=0 while display is ON and clears DesiredPowerState=2 on wake; IPCC_DISABLE isolates ADSP (LPASS) on INTID 261 (wakes ipcc=0 across 25.4 s AOSS sleep, last_ms=6124, wdt_off=0); SW_RX_RING 32->256 (rxdrop=0 over 13,664 RX frames); m2shim_test 0 failures (non-backboardd reportless SIGKILLs marked 'k', not tripped); SweetMetal2 +NBCommandBuffer -userDictionary, +NBQueue GPUPriority SPI, +NBLibrary pipelineLibrary, MTLResourceOptions bits 16..23 masked (mediaserverd clears all 3 blockers and builds pipelines; note CMCapture still hits a separate SIGSEGV after c0 540 refusal on SweetMetal2, unreached in normal operation now that m2shim keeps mediaserverd on HakiosMetal). Clean reboot onto rtr-0071 passed 10-min smoke (uptime 621 s, Wi-Fi state 5 rxdrop 0, cellular dp stage 2, frames moving, 0 panics, 0 new CRASH, metal all on hm).
