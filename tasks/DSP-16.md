# DSP-16: App launched in landscape stays blank white; launches and rotation stuck afterwards (no sleep needed)

| | |
|---|---|
| State | doing |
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
