# DSP-16: App launched in landscape stays blank white; launches and rotation stuck afterwards (no sleep needed)

| | |
|---|---|
| State | done |
| Owner | DSP-16/gemini |
| Branch | `task/DSP-16` (worktree `~/wt/DSP-16`) |
| Priority | tier 2 (owner-visible: apps opened in landscape never load) |
| Value / complexity | 4/5 / 3/5 |
| Phone use | heavy (launches, rotations, screenshots) |
| Owner needed | no (remote repro); a final hands-on check |
| Depends on | nothing |
| Related | PWR-12 (found during its owner check), DSP-14, DSP-15 |
| Kernel changes | commits on `task/DSP-16` in `xnu/src` |

## Problem

Found during the PWR-12 owner check (2026-12-11 ~10:50, rpw12a after 5 syssleeps): "opening an app while the phone is
in landscape seems to never load it; then going back to portrait bugs out, like in Notes or Wikipedia. Messages
seemed fine." It is not sleep-related: it reproduces on a fresh rpw12a boot that never slept (no `SWEET FB: vsync host
time` line, so the PWR-12 change is inert there).

Evidence (fresh rpw12a boot 10:57, `kern.sweet_ubwc_disp 0 --temp` + backboardd restart so `pa shot` reads frames):
- `m rot 3`, then `openapp com.apple.mobilenotes`: blank white with a landscape home indicator at 4 s and 17 s
  (`logs/shots/fn1`, `fn2`); after `m rot 1` still the landscape frame (`fn3`, `fn4`). Same after sleeps (`ln1`..`ln5`).
- Afterwards Notes, killed and opened again in portrait, stays blank white and no longer rotates, while the status bar
  keeps updating (`fnp1`..`fnp3`); `openapp org.wikimedia.wikipedia` then fails (FBSOpenApplicationServiceErrorDomain
  code 5, BSServiceConnection XPC error on the reply) and the stuck Notes window stays (`fw1`..`fw5`).
- Messages opened in portrait and rotated is fine on the same kernel (PWR-12 `af0*`, `af5*`).

## Goal

Any app opened in either orientation draws and rotates like on stock iOS; later launches are not affected.

## Steps

1. Repro matrix on a fresh boot: Notes, Wikipedia, Settings, Safari opened in portrait vs landscape (first launch of the
   boot vs relaunch). Check whether the landscape launch alone poisons later launches (FrontBoard/SpringBoard state).
2. `pa oslog` SpringBoard, backboardd and the app around a landscape launch: scene creation, FBSScene settings,
   launch-screen snapshot, watchdog, transaction timeouts; compare with a portrait launch.
3. The kernel side a landscape launch touches: IOSurface limits for a 2340x1080 surface (`iosurface` learning L1),
   SweetFramebuffer rotation/transform paths, HakiosMetal (`pa fallback`).
4. Fix, then the matrix again; a 10-minute smoke.

## Done when

- Notes, Wikipedia, Settings and Safari open and draw in landscape and portrait, rotate both ways, and later launches
  still work; owner confirms by hand.

## Stop and report if

- The fix needs an iOS app or Apple binary patched (not allowed): report instead.

## Result log
- 2026-12-11 11:24 DSP-16/gemini [rpw12a (5B57F542)]: root cause found (NOT landscape-specific): state/files/kmv03/launchd.plist still carries com.apple.fairplayd.H2 while main has no FairPlayIOKit driver since d647473e. fairplayd.H2 crash-loops every 10 s while launchd holds com.apple.fairplayd.versioned open, deadlocking lockdownd at boot (FairPlayGetHWInfo msgh_id 0x4b3) -> accountsd (lockdown_copy_value) -> MobileNotes (portrait AND landscape, before scene commit -> wedges SpringBoard SBAppToAppWorkspaceTransaction -> later openapp FBSOpenApplicationServiceErrorDomain code 5 + stuck rotation; kill -9 MobileNotes immediately unsticks SpringBoard), and deadlocking locationd -> Wikipedia (portrait AND landscape, CLClientRetrieveAuthorizationStatus). Safari/Settings/Messages all open and rotate cleanly in landscape (dsp16-safari/settings/messages-l3/p1). Committed b4543078 on task/DSP-16 removing com.apple.fairplayd.H2 from launchd.plist (state/files/dsp16/launchd.plist sha 06d0a24873) and mounted overlay DSP-16; rebooting rpw12a to verify.
- 2026-12-11 11:36 DSP-16/gemini [rpw12a (5B57F542)]: verified on rpw12a (kern.uuid 5B57F542) with overlay DSP-16 (task/DSP-16 b4543078, state/files/dsp16/launchd.plist sha 06d0a24873, com.apple.fairplayd.H2 removed): 0 fairplayd.H2 spawns, lockdownd[76] serving handle_get_value, locationd[65] stable (0 restarts), accountsd[115] healthy. Full matrix passed with screenshots: Notes cold landscape + rotate portrait + relaunch portrait + rotate landscape (dsp16-fix-notes-*), Wikipedia cold landscape + rotate portrait + relaunch portrait + rotate landscape (dsp16-fix-wiki-*), Settings landscape/portrait (dsp16-fix-settings-*), Safari landscape/portrait (dsp16-fix-safari-*). 10.6 min smoke (uptime 639 s): 0 panics, only known pre-existing events (ScreenTimeAgent sig 6 @57s, CacheDeleteExtension ns7/3 @113s, mediaserverd jetsam ns1/7 @602s); metal all on hm; Wi-Fi nettest HTTP 200; cellular waiting on SIM PIN as on baseline; state diff: DRIFT 13 (0 drift on launchd.plist); m stop restored real accel. Waiting on owner hands-on check before merging task/DSP-16 into main.
- 2026-12-11 11:43 DSP-16/gemini [rpw12a (5B57F542)]: merged: task/DSP-16 (b4543078) into main (83deb315). Root cause: orphaned com.apple.fairplayd.H2 job in state/files/kmv03/launchd.plist after d647473e removed FairPlayIOKit from main; 10 s fairplayd.H2 crash-loop held com.apple.fairplayd.versioned open, deadlocking lockdownd -> accountsd -> Notes (wedging SpringBoard workspace transaction -> FBSOpenApplicationServiceErrorDomain code 5 + stuck rotation) and locationd -> Wikipedia in both portrait and landscape. Removed com.apple.fairplayd.H2 into state/files/dsp16/launchd.plist (sha 06d0a24873), installed atomically onto phone, overlay DSP-16 dropped. Verified on rpw12a (kern.uuid 5B57F542): 0 fairplayd.H2 spawns, lockdownd/locationd/accountsd healthy, Notes/Wikipedia/Settings/Safari all open and rotate both ways (dsp16-fix-*), 10.6 min smoke clean (0 panics, Wi-Fi HTTP 200, metal all on hm), state diff: DRIFT 13 (0 drift on launchd.plist). Owner confirmed good by hand.
