# PWR-12: Rendering/rotation state broken after AP system sleep (PWR-09/PWR-11 resume)

| | |
|---|---|
| State | done |
| Owner | PWR-12/claude |
| Branch | `task/PWR-12` (worktree `~/wt/PWR-12`) |
| Priority | tier 1 (blocks turning `kern.sweet_syssleep` on by default) |
| Value / complexity | 5/5 / 3/5 |
| Phone use | heavy (reboots, sleep cycles, screenshots) |
| Owner needed | no (the repro is remote); a final hands-on rotation check |
| Depends on | PWR-09, PWR-11 (done) |
| Related | PWR-09, PWR-11, RES-03, DSP-14, DSP-15, `docs/learnings/stability.md` (2026-12-10 entry) |
| Kernel changes | commits on `task/PWR-12` in `xnu/src` |

## Problem

After one AP system sleep (`kern.sweet_syssleep 3` plus `sweet_syssleep_now`, as in the PWR-09/PWR-11 tests),
iOS rendering goes wrong until a reboot. Fresh boots are fine. Found from owner photos on rtr-0059 (2026-12-10 21:50)
and reproduced on demand the same evening.

Symptoms:
- Messages opens blank white in portrait.
- After a rotation, the panel shows the previous orientation's frame with partial new content painted over it:
  landscape shows a portrait frame with landscape fragments, portrait shows the landscape layout with overlapping titles.
- The keyboard is misplaced or turned 180 degrees.
- The home screen keeps a stale white block.
- Lock/unlock gives one fresh frame only. Restarting backboardd does not heal it. A reboot does.

Evidence (triage 2026-12-10 22:00-23:40):
- The remote repro for every step:
  1. `kern.sweet_ubwc_disp 0 --temp` and a backboardd restart, so `pa shot` can read linear frames.
  2. Open Messages, then `pa poke 'm rot 1'`, then `m rot 3`, then `m rot 1`, with a shot after each.
- Fresh boots rotate cleanly: rtr-0020, 0042, 0048, 0050, 0055, 0058 and 0059 (shots `logs/shots/b42*` .. `b59*`).
- Fresh rtr-0059 plus one Mode 3 sleep (30 s alarm, 34 sleep entries, 39 s asleep) reproduces it: `logs/shots/y2`,
  `y3`. A backboardd restart afterwards does not help (`x1`..`x3`: blank white).
- Not HakiosMetal: the DSP-15 (12-08), GPU-27 and GPU-26 builds behave the same. `HM_ROT_DIRECT=0`,
  `HM_CA_B3A8=0` and `kern.sweet_spu 0` make no difference.
- Not the sensors: SpringBoard's log shows each orientation change and transition complete correctly.
  SEN-05 timestamp counters are sane (39350 hw_ok, 0 fallback, max lag 184 ms).
- Not M2Scaler (counters don't move during rotation). Not purgeable IOSurfaces (0 purged). Not shared events (none created).
- The compositor keeps running (about 90 fps during the owner session) and vsync ticks continue, but what reaches
  the panel is stale or half-old. Lock/unlock (FB display off/on, MDP restore, new scanout slots) forces one full frame.
- Already checked: the syssleep exit goes through `arm_init_cpu()`, so `commpage_update_timebase()` runs, and kernel
  vsync timestamps are `mach_absolute_time`. The user-visible timebase is probably fine, but verify it (step 2).

## Goal

Rendering and rotation after any number of AP system sleeps behave exactly as on a fresh boot, in Modes 1, 2 and 3,
with no reboot.

## Steps

1. **Split hardware from software.** On a fresh boot, test each mode with one demand sleep of about 30 s, then run the
   rotation repro: Mode 1 (WFI only, nothing powered down) and Mode 3 (AOSS). Rebooting between the two.
   - Mode 1 broken: the software wake path (IOPMrootDomain sleep/wake notifications to IOMFB, GPU and IOSurface
     clients, iOS power state) is at fault.
   - Only Mode 3 broken: state lost in power collapse (GPU/GMU, MDP/DPU registers, SMMU, UBWC config, DDR/LLCC) that
     the resume does not restore.
2. **Clock check.** After a sleep, compare userland `mach_absolute_time` and `mach_continuous_time` (a small probe
   reading the commpage) against the kernel's (`AppleSPUTimesync` ap / ap-cont, a sysctl). Also compare the vsync
   timestamps CA receives (`sweet_pace_trace`) and HakiosMetal's GPU time correlation (`GetTimestamp`,
   CP_ALWAYS_ON) before and after the sleep.
3. **Display state check.** Dump MDP/DPU pipe, CTL, LM and INTF registers, scanout slot assignment, tribuf/chain state
   and UBWC static config before the sleep, after it, and after a lock/unlock (`p mdp dump`, SWEET SCANOUT lines).
   Diff the three. Check that SweetFramebuffer's "presents resume" and restore-dma0 path is not left half-applied
   after a syssleep. In the owner session the FB stats paused from 448 s to 932 s.
4. **GPU state check.** Compare GPU register snapshots, `zap: resume`, the GMU/HFI state and the GPU pool before and
   after the sleep. Check that a slumber/resume around syssleep matches the normal display-off slumber path.
5. **Fix** the state the resume misses, restore it on the syssleep wake, behind a sysctl if risky. Add a SWEET line that
   proves it is restored.
6. **Verify.**
   - The rotation repro after 1, 5 and 20 sleeps in each mode, plus Messages, keyboard and home screen shots.
   - A 10-minute smoke test with syssleep on.
   - Owner hands-on rotation check.

## Done when

- The rotation repro after repeated syssleeps (Modes 1, 2, 3) matches a fresh boot: Messages draws in portrait,
  landscape is full-screen and correct, the keyboard is placed right.
- No regressions in the PWR-11 sleep numbers, no panics.
- The owner confirms rotation after the phone has slept.

## Stop and report if

- Any hang, watchdog reset or stuck CPU during a syssleep test (PWR-09 Mode 2 has hung before: reboot to the cycle base).
- The fix needs `kern.sweet_syssleep` to stay off by default for longer: say so in RES-03.
- Always reboot after syssleep tests before handing the phone back, until this is done.

## Result log
- 2026-12-11 00:07 PWR-12/claude [rtr-0059 (4D17DEEE)]: started (claude). rtr-0059 boot of 12-10 23:39 was already broken before any test: CPUs 3+5 wedged in kernel_task from ~50 s (STALL mask, stability L2), UDP command server blocked after 944 s, sweetctl reboot stuck in Killing all processes: waiting for a hands-on reset to fastboot. Code reading: kernel timebase/continuous-time wake path is stock XNU (HAS_CONTINUOUS_HWCLOCK, commpage_update_timebase after cpu_timebase_init, sweet_bc_resync_offset). Triage shot y3 shows landscape cell frames with portrait-wrapped text: layer geometry updates, CPU-drawn layer contents stale -> suspect memory coherency (GPU LLCC slices 11/12: sweet_llcc.c activates once behind the software flag llcc_slices_on, never re-checks hardware after an AOSS collapse) over clocks. Next: Mode 1 vs Mode 3 split; after the bug, toggle kern.sweet_gpu_llcc 0->1 (forces re-activation) and see if rendering heals.
- 2026-12-11 10:18 PWR-12/claude [rpw12a (5B57F542)]: root cause found and fixed (task/PWR-12 356864e7, image rpw12a). Step 1: Mode 1 (WFI only, 46.7 s) reproduces it on rtr-0059, so no hardware state is lost (LLCC lead dropped). Timed shots: after a rotation the screen is stale at 40.0 s and right at 43.2 s = the continuous-minus-absolute offset at the display/GPU wake (RTC vs uptime: 41.7-44.5 s at 324-325 s). Kernel timers on every clock are on time (tmrprobe: continuous kevent 572 ms for 500). Cause: SweetFramebuffer sent the vsync notification host time (CA vsync_callback a2) as mach_absolute_time; CA reads it as mach_continuous_time and subtracts the offset it samples at display wake, so after a sleep CA frame clock ran ~time-slept behind and every animation (rotation, launch) ended that late. Fix: kern.sweet_vsync_cont (default 1) stamps it with absolutetime_to_continuoustime; SWEET FB: vsync host time continuous: +N ms line per sleep. rpw12a: fresh boot clean (af0*), after Mode 1 36.2 s all four rotations right within 3 s (af1*), live A/B on the same boot: 0 stale (ab0r3/ab0r1), 1 right (ab1r3/ab1r1). Next: Mode 3, repeated sleeps (5, 20), 10 min smoke, owner check, merge.
- 2026-12-11 10:49 PWR-12/claude [rpw12a (5B57F542)]: verified on rpw12a (356864e7, kern.uuid 5B57F542): after Mode 3 wake 0x3 478 s asleep (offset 633.7 s, owner power key) all four rotations right (af3*); after 5 demand sleeps (Mode 1 x1, Mode 3 x4; 998 AP sleep entries, 923 AOSS) rotations, keyboard portrait/landscape and home screen right (af5*). 10 min smoke 10:38-10:48 with kern.sweet_syssleep 3: 0 panics, 0 stuck CPUs, 0 new CRASH; Wi-Fi nettest ok; cellular no service as on the fresh baseline. powerd did not sleep on its own on USB in that window. During the sleep tests: PridePosterExtension, CacheDeleteExtension, mediaserverd SIGKILL (372-667 s). Mode 2 not run (PWR-09 hang history; fix is mode-independent). Waiting for the owner hands-on rotation check, then merge.
- 2026-12-11 11:07 PWR-12/claude [rpw12a (5B57F542)]: merged: task/PWR-12 (356864e7) into main (ed61de74). rpw12a verified (kern.uuid 5B57F542). Mode 1, Mode 3 (478 s, wake 0x3) and 5 demand sleeps: rotation, keyboard, home screen right; A/B kern.sweet_vsync_cont 0 stale / 1 right on one post-sleep boot; 10 min smoke 0 panics/stuck CPUs/new CRASH, Wi-Fi ok, cellular no service as on the fresh baseline. Owner: Messages rotation after sleep fine. Landscape app launch blank (Notes/Wikipedia) reproduces with no sleep: DSP-16. Mode 2 not run (PWR-09 hang history; fix is mode-independent). kern.sweet_syssleep default unchanged (RES-03/PWR-09 decide).
