# KMV-08: Bake remaining boot sysctls into kernel defaults and prune retired launchd jobs

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/KMV-08` (worktree `~/wt/KMV-08`) |
| Priority | tier 2 of 4 |
| Category | Userland -> kernel |
| Value / complexity | 4/5 (eliminates boot-time sysctl race against CommCenter/mediaserverd/GPU + removes 5 dead launchd jobs & leftover shims) / 1/5 |
| Phone use | light (one RAM boot + `state diff` + 10-min smoke check) |
| Owner needed | yes (owner OK before retiring files from the phone manifest) |
| Depends on | nothing |
| Related | KMV-04, KMV-05, KMV-07, TEL-12 |
| Kernel changes | commits on `task/KMV-08` in `xnu/src` (compiled sysctl defaults + optional dead-patch cleanup) |

## Problem

From the 2026-12-06 kernel-completeness audit (`main` `82ba1b25`):
1. **17 `[sysctl]` overrides in `state/redfin.toml` are still applied late at boot by `org.iosonpixel.sweetearly` (`phone/boot/sweet-early.sh`)**, racing `CommCenter`, `mediaserverd`, and GPU init:
   - Cellular/QMUX: `kern.sweet_data_fwd=1`, `kern.sweet_qmi_rules=1`, `kern.sweet_abp_readyms=2000`, `kern.sweet_mdm_crash=1`, `kern.sweet_qmi_republish=4`, `kern.sweet_qmi_republish_wait_s=45`, `kern.sweet_qmi_republish_ms=3000`
   - Voice: `kern.sweet_voice_opts=1920`, `kern.sweet_voice_auto=1`, `kern.sweet_voice_gain_rx=6`, `kern.sweet_voice_gain_tx=4`
   - Scheduler/CoreMotion/Surface/GPU: `kern.sweet_clpc=15`, `kern.sweet_cm=1`, `kern.sweet_surf_coh=2`, `kern.sweet_gpu_dcvs=1`, `kern.sweet_gpu_dcvs_floor=625`, `kern.sweet_gpu_slumber=1`
2. **5 retired userland daemon jobs are still registered in `/System/Library/xpc/launchd.plist`** and launched at boot only to exit `0`:
   - `org.iosonpixel.wland` (`kern.sweet_wlan_kernel=1`)
   - `org.iosonpixel.btd` (`/dev/btbridge` omitted by `sweet_bt.c`)
   - `org.iosonpixel.sweetlocd` (`kern.sweet_loc_kernel=1`)
   - `org.iosonpixel.venusd` (`kern.sweet_venus_kernel=1`, `KMV-01`)
   - `org.iosonpixel.sensdprobe` (`phone/boot/sensd-probe.sh` still loops up to 100 s waiting for `fastrpcd.log` `'init2 ok'` and runs `sensd --list` before `sensd --daemon` exits `0`!)
3. **Unused/superseded userland files & dead hooks remain**:
   - `/var/local/lib/SweetHaptics.dylib` (unused; haptics go through `RedwoodAudio.driver` `"Actuator"` -> `/dev/redwood-haptic`, `sweetui=1` is not in bootargs)
   - `/var/local/bin/sweet-sysctl.sh` (superseded by `sweet-early.sh`), `/var/local/bin/cell-data-up.sh` (superseded by `TEL-12`)
   - Dead `SweetFPS.dylib` cellular hooks (`SweetCell.m`, `SweetCT.m`, `SweetPIN.m`) and `SweetHUD.m`'s 5 s `sweetctl boot-apply --once` spawn in `SpringBoard`
   - Opt-in dead `CommCenter` binary-patching code in `xnu/src/bsd/dev/sweet_abp.c` (`sweet_abp_dyld_hook` / `sweet_cc_datacap_hook`, both default off since `TEL-12`) — verify whether to keep as emergency fallback or remove cleanly.

## Goal

Compile all 17 baseline `[sysctl]` values as XNU defaults (following `KMV-04`'s pattern), prune the 5 dead daemon jobs from `/System/Library/xpc/launchd.plist` (especially `sensdprobe`), keep `sweet-early.sh` minimal (scratch wipe + temporary overrides only), and retire unused binaries from `state/redfin.toml`.

## Steps

1. Audit each of the 17 sysctls in `state/redfin.toml` `[sysctl]` against its definition in `xnu/src` (`ctx sysctl`) and verify whether any has ordering side effects if defaulted on at boot (e.g. `sweet_gpu_dcvs`/`sweet_gpu_slumber`, `sweet_mdm_crash`, `sweet_voice_auto`).
2. Update the compiled defaults in `xnu/src`, move those keys from `[sysctl]` to `[sysctl_expect]` in `state/redfin.toml`, and build + RAM-boot verify with an empty `/var/local/sweet-sysctl.conf`.
3. Rebuild `/System/Library/xpc/launchd.plist` without `org.iosonpixel.{wland,btd,sweetlocd,sensdprobe,venusd}` (keeping binaries on disk or retiring them per owner preference — confirm before deleting fallback binaries).
4. Retire `/var/local/lib/SweetHaptics.dylib` and `/var/local/bin/sweet-sysctl.sh` (and `cell-data-up.sh` if confirmed unused), and remove `SweetHUD.m`'s `sweetctl boot-apply` spawn if no longer used.

## Done when

Booting with an empty `sweet-sysctl.conf` produces zero `state diff` drift on all expected sysctls, none of the 5 retired daemon jobs spawn at boot, and 10-min smoke (Wi-Fi, BT, cellular, audio, video, GPU, sensors, GNSS) passes.

## Stop and report if

Any of the 17 sysctls panics or regresses when enabled at early kernel init rather than late userland init, or before deleting any fallback binary on the phone (owner OK required).

## Result log
