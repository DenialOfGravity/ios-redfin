# RES-03: Owner hands-on validation for Wave 1 + Wave 2 (MED-08, PWR-09, GPU-26)

| | |
|---|---|
| State | doing |
| Owner | RES-03/mcp |
| Branch | `task/RES-03` (worktree `~/wt/RES-03`, or close directly on `main` once validated) |
| Priority | tier 1 of 4 |
| Category | Implemented, not finished/validated |
| Value / complexity | 5/5 (closes human hands-on sign-off on merged MED-08, PWR-09, and GPU-26, and gates flipping `kern.sweet_syssleep` default-on) / 1/5 |
| Estimate | 0.25 agent-days (~15–20 min interactive hands-on session) |
| Phone use | medium (interactive eyeball + incoming call/SMS + brief post-reset GPU/sleep checks) |
| Owner needed | yes (physical Power+Vol-Down fastboot reset, incoming call + SMS while asleep, visual HDR10/SDR/thumbnail glance) |
| Depends on | `MED-08` (merged `2c7ed2f5`), `PWR-09` (merged `475e8f68`), `GPU-26` (merged `ac54ca74`, `HakiosMetal.bundle` `main-ac54ca74c3` in `state/redfin.toml` `b487a228`) |
| Related | MED-08, PWR-09, GPU-26, SEN-05, RES-01, RES-02 |
| Kernel changes | none expected (validation only; flip `kern.sweet_syssleep` default `0 -> 1` in a tiny commit or follow-up once Step 2 passes) |

## Problem

Wave 1 (`MED-08` @ `2c7ed2f5`) and Wave 2 (`PWR-09` @ `475e8f68` and `GPU-26` @ `ac54ca74`, signed `HakiosMetal.bundle` `main-ac54ca74c3` @ `b487a228`) were merged into `main` while the owner was away from the phone:
- `MED-08` passed automated `qlthumb_probe` (8/8 cold-cache HDR10 thumbs, `ThumbnailExtension` 6.53 -> 3.80 MB, 0 `ns 1 code 7` kills boot-wide), needing only an owner glance in Files/QuickLook.
- `PWR-09` passed 54/54 Mode 1 (WFI) sleep/wake cycles on `rtr-0057` (`0` panics/barks/drift), but Mode 2 (PSCI cluster) hit a `reset_vector` whitelist hang with WDT paused; the fix (`e2af32e5`, merged at `475e8f68`) is built and ready, leaving Mode 2/3 verification, screen-off drain, and the owner incoming call + SMS wake test.
- `GPU-26` passed Part 1 live HDR10 verification on `rtr-0057` (`0.0%` negative pixels, `dmcurve.py` fixed, `logs/gpu26/w30r-p1.png` clean) and all host/compiler gates for Parts 2+3 (`437/437 + 18/18 + 221/221` A635/A620, `ir3sweep 135/141`), but on-device checks for Parts 2+3 were blocked by the `PWR-09` hang and still need post-reset live checks + owner visual glance.

## Goal

Recover the phone from fastboot, boot `main`, apply `state/redfin.toml`, complete the remaining live checks and owner hands-on sign-offs for `MED-08`, `PWR-09`, and `GPU-26`, and record a one-line pass/fail verdict per item. Flip `kern.sweet_syssleep` default-on once Step 2 passes (or spawn a scoped follow-up task if any item fails).

## Steps

### Step 0 — Recover & deploy `main`
1. **Owner (physical):** Hold **Power + Vol-Down** to reset the phone into fastboot.
2. Build & boot `main` (`xnu`), apply `state/redfin.toml` (`HakiosMetal.bundle` `main-ac54ca74c3`), and drop the stale `GPU-26` overlay (`pa overlay drop GPU-26`).

### Step 1 — `MED-08` QuickLook scrubber thumbnails (Owner glance)
1. Open **Files** -> `/var/local/scratch/Jellyfin-1080p-HDR10.mp4` (or another video in Files/QuickLook).
2. Confirm scrubber thumbnails render cleanly without blanking or `ThumbnailExtension` jetsam kills (`0` `ns 1 code 7` lines in `pa klog`).

### Step 2 — `GPU-26` Native Format 500/P010 + HDR10 colours (Live checks + Owner glance)
1. **Automated post-reset checks (agent):**
   - Run `tools/agent/prof/mosaic.sh` (`16/16` exact gate).
   - Exercise QuickLook HDR10 (`TearsOfSteel-720p-HDR10.mp4`, `Jellyfin-1080p-HDR10.mp4`), Photos 1080p/4K (`IMG_0308.MOV`, `IMG_0309.MOV`), Safari video, and Camera viewfinder; verify `0` decode copies, lower pool MB, fps parity, and `0` new `backboardd`/`SpringBoard`/`mediaserverd` crashes.
   - Run memory-pressure check (10–15 apps) and `pa fpsbench` v4.
2. **Owner visual glance:**
   - Check HDR10 video colours in Files/QuickLook (`Jellyfin-1080p-HDR10.mp4`, `TearsOfSteel-720p-HDR10.mp4`) — confirm no dark/orange cast and clean shadows/highlights.
   - Check SDR video colours & chroma siting in Photos (`1080p`/`4K`) and Safari.
   - Check SDR UI / scrubber / Control Center brightness (`kern.sweet_edr`) while HDR video is playing.

### Step 3 — `PWR-09` AP System Sleep Mode 2/3, drain, & incoming call/SMS wake (Live checks + Owner)
1. **Automated post-reset checks (agent, with `kern.sweet_syssleep=1` inside bounded test windows):**
   - Verify `e2af32e5` fix on Mode 2 (PSCI cluster sleep) and Mode 3 (AOSS) across 10+ sleep/wake cycles (`pa sleep`/`pa wake` + real `powerd` idle sleep) with `0` panics, `0` watchdog barks, all 8 CPUs, Wi-Fi `state 5`, cellular `link 2`, display/touch, `SEN-05` `tsync`/`nm=0`, and `< 1–2 s` clock drift.
   - Measure screen-off drain (`tools-claude/pwr-drain.sh` / `kern.sweet_chg_state`) vs PWR-03's `282 mA` baseline (and check AOSS/CXSD/AOSD residency).
2. **Owner hands-on wake test:**
   - With `kern.sweet_syssleep=1`, let the phone enter screen-off idle sleep.
   - Place **1 incoming phone call** and send **1 SMS** from another phone; confirm the Pixel 5 wakes promptly, rings, and receives the SMS cleanly.
   - *(Optional)* Unplugged 30–60 min screen-off drain run.
3. Once Step 3 passes, flip `kern.sweet_syssleep` default `0 -> 1` on `main`.

## Done when

- All three areas (`MED-08`, `GPU-26`, `PWR-09`) have recorded pass/fail verdicts in the Result log.
- `kern.sweet_syssleep` default flipped to `1` (if Step 3 passes), or a scoped follow-up task filed for any failure.

## Stop and report if

- A call or SMS is missed while asleep, or a watchdog bark/reset occurs in Mode 2/3.
- Any visible HDR10/SDR colour or chroma-siting regression vs `HM_YCBCR=decode`, or new `backboardd`/`SpringBoard`/`mediaserverd` crashes.

## Result log
- 2026-12-10 WAVE2-INT/antigravity: Created on owner request to consolidate deferred Wave 1 + Wave 2 hands-on checks (`MED-08`, `PWR-09`, `GPU-26`) after merging `task/PWR-09` (`475e8f68`) and `task/GPU-26` (`ac54ca74`) into `main`.
- 2026-12-10 21:26 RES-03/mcp [rtr-0058 (2C04C766)]: Step 3 partial (claude): PWR-09 Mode 2 fix (e2af32e5) verified on rtr-0058 (main 5abdf18e, kern.uuid 2C04C766): 57 sleeps, 162 PSCI cluster power-downs resumed, 0 PSCI errors, wakes alm 1/usb 8/wlan 39, 0 s clock drift, 0 panics/CRASH; kern.sweet_syssleep back to 0. Root cause of the 12-10 13:55 hang on rtr-0057 = reset_vector whitelist (pre-fix). Separate: rtr-0058 first boot wedged CPUs 1+3 at boot (intermittent, 1 of 2 boots), which blocks syssleep. Still to do: Mode 3 (AOSS), drain, owner call/SMS wake, default-on flip.
- 2026-12-10 21:34 RES-03/mcp [rtr-0058 (2C04C766)]: Step 3 Mode 3 (claude, owner present): AOSS syssleep verified on rtr-0058 (2C04C766). Run A wake 0x1f alarm 30: 52 sleeps, 198 PSCI AOSS power-downs resumed, 45 RPMh flushes, 0 PSCI err. Run B wake 0x3: one 92 s AOSS sleep woken by calendar alarm (rel alarm_s 45 did NOT fire first: check why), powerd re-slept at once with next alarm +42933 s, owner power key woke it after 45.8 s. Total 119 sleeps, 0 panics/barks/stuck CPUs, 0 s clock drift, only CRASH CacheDeleteExtension ns 7 code 3 (extension check-in timeout at sleep entry). Drain hint: with wake 0x3 psci aoss count jumped to 522506 in ~140 s asleep (~3.7k/s), so non-wake SPIs (likely USB/WLAN traffic) still pull CPU0 out of PSCI; fix before drain measurement. kern.sweet_syssleep back to 0, wake 0x1f. Left: rel alarm bug, non-wake SPI churn, unplugged drain, owner call/SMS wake, default-on flip.
- 2026-12-10 21:50 PWR-11/claude [rtr-0059 (4D17DEEE)]: PWR-11 merged (4d28dda1): rel alarm + PSCI bounce fixes for Mode 2/3; RES-03 Step 3 left: unplugged drain, owner call/SMS wake, default-on flip (boot main incl. 4d28dda1 first).
