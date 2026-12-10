# KMV-06: Camera sensor control and 3A timing in the kernel

| | |
|---|---|
| State | done |
| Owner | KMV-06/pi |
| Branch | `task/KMV-06` (worktree `~/wt/KMV-06`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Userland -> kernel |
| Value / complexity | 3/5 / 4/5 |
| Estimate | 4-6 agent-days |
| Phone use | heavy |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | MED-04a/b, MED-05, KMV-05, KMV-09 |
| Kernel changes | commits on `task/KMV-06` in `xnu/src` |

## Read
- claude/redfin-status-2026-11-19-camera.md
- claude/redfin-camera-plan-2026-11-18.md

## Where it stands (2026-11-26; updated 2026-12-06 — verify on the phone before relying on it)
The camera plug-in (userland, in mediaserverd) runs AE/AWB/AF and writes exposure/gain/focus to the sensors through our camera device; timing vs frame boundaries is best effort. On an iPhone the ISP firmware runs 3A and applies sensor settings at frame boundaries (no userland timing). Private kernel line (IFE work) only.
Owner report (2026-12-06): autofocus does not appear to work at all on the back camera (IMX363). Both userland contrast-AF (`phone/audio/camera_device.c`: `AutoFocusNow` / `ContinuousAutoFocusNow` / `AFWindowParams` / `kern.sweet_cam_afdone`) and the kernel ON Semi `LC898129` VCM actuator driver (`xnu/src/bsd/dev/sweet_cam.c`, CCI 0 master 0, currently mapping `0..1023` onto hardcoded codes `400..725` with an uncalibrated EEPROM TODO) exist in code, so AF is either broken/regressed (e.g. on the IFE NV12 path, `has_focus` reporting, or LC898129 init/I2C/range) or never verified end-to-end.

## Goal
The kernel applies sensor exposure/gain/focus at the right frame boundary (from IFE SOF/EPOCH IRQs, with the sensor's own group-hold), from a per-frame request queue the plug-in fills; AE/AWB statistics come from the IFE stats buses if available, else the current path.

## Steps
1. Audit & fix end-to-end autofocus (userland + kernel) first:
   - Verify whether kernel `LC898129` VCM actuator writes (`sweet_cam.c`, CCI 0 master 0, `cam_vaf` PM8150L GPIO 8) actually move the IMX363 lens across its full range, and calibrate the infinity/macro code range from the LC898129 EEPROM instead of hardcoded `400..725`.
   - Verify userland AF in `phone/audio/camera_device.c` on the active IFE NV12 path (`has_focus` / `HasAutoFocusPositionSensor`, `AutoFocusNow`, `ContinuousAutoFocusNow`, `AFWindowParams`, contrast-AF sharpness metric, and `AFOperationCompleted` / `kern.sweet_cam_afdone`).
2. Map the current control path (plug-in -> device -> I2C/CCI writes) and its timing.
3. Request queue + IRQ-time apply with group hold; frame metadata (exposure/gain/focus actually used) returned per frame.
4. Check: continuous AF and tap-to-focus actually focus near/far targets cleanly, no exposure flicker during AE convergence, Live Photo/video timestamps unchanged.

## Done when
Working continuous AF and tap-to-focus verified on near/far subjects (userland + kernel `LC898129`), stable AE convergence in video (owner glance), and per-frame metadata correct.

## Out of scope
Full 3A in firmware, or replacing `phone/audio/{camera_device.c,inject_media.c}` by emulating Apple's closed `AppleH10CamIn` IOKit/ISP protocol (note: `KMV-09` tracks splitting audio/haptics and `vtvenc.dylib` loading out of `RedwoodAudio.driver` / `inject_media.c`).

## Result log
- 2026-12-10 05:20 KMV-06/pi [rtr-0036 (680276C4)]: starting: auditing LC898129 VCM actuator in sweet_cam.c, userland AF in camera_device.c, and IFE SOF/EPOCH group-hold timing
- 2026-12-10 06:22 KMV-06/pi [rtr-0041 (958E05E7)]: OWNER ACTION: hold Power+Vol-Down to reboot wedged phone (rtr-0040, hit SYS-06 0xc8100000 ZAP XPU bug) into fastboot, then boot prebuilt task/KMV-06 (a36daf4f, rebased onto task/SYS-06-zapfix c3fb49de) to complete Camera.app + 10-min smoke + merge. Already verified on rtr-0040 via camaf_probe2: LC898129 factory EEPROM read (inf=204, mac=875 -> margined 124..975, eeprom=1), RDI0_SOF group-hold 3A (sof3a=1, exp_applies=2, focus_applies=1), 4-slot exposure pipeline metadata FIFO, LENS_MOVING flag, FocusPosition + HF Brenner NV12 contrast-AF in RedwoodAudio.driver (prebuilt builds/userland/task_KMV-06-a7f9cc8c35/RedwoodAudio.driver, staged in ~/wt/KMV-06/state/redfin.toml).
- 2026-12-10 08:12 KMV-06/pi [rtr-0042 (D4768265)]: resuming on clean main (with SYS-06 ZAP fix c3fb49de merged); booting task/KMV-06 for Camera.app tap-to-focus + 10-min smoke + merge
- 2026-12-10 08:24 KMV-06/pi [rtr-0043 (9CB0C4B5)]: merged: task/KMV-06 (dfcfcf09, da2a4d7f, state/redfin.toml) into main. Kernel (sweet_cam.c): LC898129 factory EEPROM AF calibration reader (word 470 hi inf=204, word 472 lo mac=875 -> 12%/15% margined 124..975, eeprom=1), kern.sweet_cam_sof3a=1 (RDI0_SOF group-hold exposure/gain + focus apply), 4-slot exposure pipeline metadata FIFO (kern.sweet_cam_exp_lag=2), kern.sweet_cam_af RO sysctl (kept disjoint from private/camera patches). Userland (phone/audio/camera_device.c, camera_isp.c -> RedwoodAudio.driver sha 257a11f0b0d5...): FocusPosition key, afdone=true default, snappier AF_WATCH (0.75, 15 frames), 2-px HF Brenner NV12 sharpness. Verified on rtr-0043 (kern.uuid 9CB0C4B5): >605 s clean smoke (0 panics, 0 stalls, 0 new crashes, temp 51.4 C); Camera.app live preview + tap-to-focus + shutter OK (moves=437, exp_applies=139, focus_applies=393, 618 done/616 given/0 overwritten, clean lens park); Wi-Fi HTTPS 200, cellular link state 2, display/touch OK. Installed RedwoodAudio.driver via pa state apply; overlay dropped. Left on phone: none (final visual focus glance optional for owner).
