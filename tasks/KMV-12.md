# KMV-12: Final userland-to-kernel remnants: QSEE GK credential/FPC flags, front/UW IFE+IPE offload, and AppleH10CamIn research

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/KMV-12` (worktree `~/wt/KMV-12`) |
| Priority | tier 3 of 4 |
| Category | Userland -> kernel |
| Value / complexity | 3/5 (closes the last untracked userland->kernel remnants after KMV-01..10: removes stop-gap FPC files, offloads front/UW sensors onto HW ISP, and scopes the final mediaserverd camera swizzle layer) / 4/5 (Part A 2/5, Part B 3/5, Part C research 3/5 / impl 5/5) |
| Phone use | light for Part A (Touch ID enrol/match check); medium for Part B (front/UW camera photo+video checks); none for Part C Phase 1 (desk research) |
| Owner needed | yes for Part A (owner OK before retiring files/launchd job or migrating `/var/local/tz/gk/handle-7e000001` if Touch ID re-enrol is needed); optional visual check for Part B; Phase 1 Go/No-Go sign-off for Part C |
| Depends on | nothing (`KMV-02`, `KMV-06`, `MED-04d`, `MED-05` all done; Part A coordinates with `SYS-07`; Part C coordinates with `KMV-09` and `KMV-11`) |
| Related | KMV-02, KMV-05, KMV-06, KMV-09, KMV-11, MED-04d, MED-05, SYS-07 |
| Kernel changes | commits on `task/KMV-12` in `xnu/src` (`sweet_qsee.c`, `sweet_fpcd.c`, `sweet_cam.c`, `sweet_icp.c`) for Parts A & B; none in Part C Phase 1 |

## Problem

From the 2026-12-10 kernel-completeness audit (`main` `ff7f5559`), **0 active userland hardware daemons**, **0 runtime `/dev/pmem` consumers**, and **0 boot `[sysctl]` overrides** remain, and every other kernelization workstream (`KMV-09`, `NET-06`, `KMV-11`, `PWR-09`, `SYS-07`, `SEN-05`, `PWR-10`, `NET-07`) is already tracked. Three untracked userland-to-kernel remnants remain:

1. **Part A — Stop-gap FPC/Gatekeeper files & fallback launchd job (left over after `KMV-02`):**
   - `xnu/src/bsd/dev/sweet_qsee.c:1503` (`sweet_qsee_fpc_authorize_enrol`) still reads the stop-gap plaintext credential file `QSEE_GK_PW_PATH` (`/var/local/fpc/gk-test.pw`, noted in `state/redfin.toml` as `"STOP-GAP enrol credential (gk-test-file) until the kernel-derived GK password (audit 5.4)"`) to call Gatekeeper `0x1002` against `/var/local/tz/gk/handle-7e000001`.
   - `xnu/src/bsd/dev/sweet_fpcd.c:95` (`ALLOW_MATCH_PATH`) still checks userland marker file `/var/local/fpc/allow-match` instead of a kernel-owned sysctl default (unlike `KMV-05`).
   - `com.redfin.sweetfpcd` is still registered in `/System/Library/xpc/launchd.plist` (kept intentionally during `KMV-02` bring-up as a `sweetqseekernel=0` fallback, so it spawns at boot just to exit `0` while `kern.sweet_qsee_kernel=1`).

2. **Part B — Front (`IMX355`) and ultra-wide (`IMX481`) sensors still use userland CPU ISP (`camera_isp.c`):**
   - `phone/audio/camera_device.c:3678` restricts `kern.sweet_cam_ife` to `s->camera->sensor == 1` (back wide `IMX363`).
   - Front (`sensor == 2`, `IMX355`) and ultra-wide (`sensor == 3`, `IMX481`) still fall back to the 2,021-line userland CPU demosaic/ISP in `phone/audio/camera_isp.c` instead of the in-kernel Titan 175 IFE + ICP/IPE hardware pipeline (`sweet_cam.c` + `sweet_icp.c`, proven on `IMX363` in `MED-04d`).

3. **Part C — Last major non-native userland swizzle layer: Camera `FigCaptureDevice` / `inject_media.c` vs native kernel `AppleH10CamIn`:**
   - Once `KMV-09` moves audio/haptics to kernel `IOAudio2Device` and drops `vtvenc.dylib` `dlopen` from `inject_media.c`, the **only** reason `/System/Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver` must still stay loaded inside `mediaserverd` is the ~8.9k-line camera capture swizzle layer: `phone/audio/camera_device.c` (4,849 L), `camera_isp.c` (2,021 L), and `inject_media.c` (2,076 L, 10 `CMCapture`/`BW*` swizzles + `FigFlashlight` fallback).
   - No Phase 1 ABI feasibility check has been done on whether `AppleH10CamIn` / `H10ISP.mediacapture` can reasonably be backed in XNU (or whether it should be formally closed as NO-GO like `AppleAVE2` / `AppleJPEGDriver` / stock `BlueTool`).

## Goal

- **Part A:** Replace `/var/local/fpc/allow-match` with a kernel sysctl default (`kern.sweet_mesa_allow_match=1`, opt-out `0`), design/implement a kernel-derived Gatekeeper enrol credential retiring `/var/local/fpc/gk-test.pw` (coordinating with `SYS-07` and without touching RPMB blindly), and — with owner OK — prune `com.redfin.sweetfpcd` from `launchd.plist`.
- **Part B:** Extend the in-kernel IFE + ICP/IPE hardware pipeline (`sweet_cam.c` / `sweet_icp.c`) to front `IMX355` (and ultra-wide `IMX481`), retiring CPU ISP from normal capture on all cameras.
- **Part C (Phase 1 Desk Research & Go/No-Go only):** Disassemble iOS 16.7 `H10ISP.mediacapture` / `CMCapture` -> `AppleH10CamIn` / `AppleH10CamInUserClient` matching, external-method selector table, and frame/metadata delivery ABI, and produce a clear Go/No-Go verdict before any kernel camera-ABI work is attempted.

## Steps

### Part A — FPC/GK Credential & Flag Cleanup
1. Audit `ALLOW_MATCH_PATH` in `xnu/src/bsd/dev/sweet_fpcd.c` and replace with `kern.sweet_mesa_allow_match` (default `1`, matching `KMV-05`); verify Touch ID match/lockout behavior and retire `/var/local/fpc/allow-match` (with owner OK).
2. Design kernel-derived Gatekeeper enrol credential for `sweet_qsee.c` (`sweet_qsee_fpc_authorize_enrol`) using hardware-bound entropy (coordinated with `SYS-07` QSEE `keymaster64`) and document safe migration off `/var/local/fpc/gk-test.pw` / `/var/local/tz/gk/handle-7e000001`. **Stop for owner sign-off** before writing any GK RPMB enrol/migrate flow.
3. Confirm with owner whether `com.redfin.sweetfpcd` can be pruned from `/System/Library/xpc/launchd.plist` (leaving `/var/local/bin/sweetfpcd` on disk as manual fallback if desired).

### Part B — Front (`IMX355`) & Ultra-Wide (`IMX481`) Hardware IFE + IPE Pipeline
4. Inspect `sweet_cam.c`, `sweet_icp.c`, `private/camera/` overlay, and `phone/audio/camera_device.c:3678` for sensor-specific Bayer order, CSID/IFE/IPE dimensions, LSC/CCM tuning, and format assumptions currently hard-coded to `sensor == 1` (`IMX363`).
5. Enable hardware IFE (and IPE IQ where supported) for `IMX355` (and `IMX481`) behind an opt-in/default switch (`kern.sweet_cam_ife_all` or bitmask on `kern.sweet_cam_ife`), keeping `camera_isp.c` only as emergency fallback; verify front & UW preview, photo, and video on device with 0 SMMU faults and clean color/orientation.

### Part C — Phase 1 Research & Go/No-Go: `AppleH10CamIn`
6. Inspect `H10ISP.mediacapture` and `CMCapture` in the iOS 16.7 dyld shared cache (`d22ap`) to inventory `AppleH10CamIn` / `AppleH10CamInUserClient` matching keys, selector count, shared-memory / IOSurface transport, and ISP firmware/tuning blobs required.
7. Commit a concise Phase 1 Go/No-Go architecture report in `tasks/KMV-12.md` (same gate pattern as `KMV-09` / `NET-06` / `MED-07`) and stop for owner decision before any Part C implementation.

## Done when

- **Part A:** `allow-match` replaced by kernel sysctl, GK credential derivation implemented/verified (or explicitly folded into `SYS-07` Phase 2 with owner sign-off), and `com.redfin.sweetfpcd` launchd disposition confirmed by owner.
- **Part B:** Front `IMX355` (and `IMX481` if supported by IFE/IPE tuning) run on the kernel hardware IFE+IPE pipeline cleanly on a RAM boot without CPU ISP demosaic.
- **Part C (Phase 1):** Written Go/No-Go report on `AppleH10CamIn` committed to `tasks/KMV-12.md`.

## Stop and report if

- Part A requires touching GK RPMB blocks (`1642..1689`) or re-enrolling Touch ID fingerprints — get explicit owner approval first.
- Part B hits private-overlay-only IFE/CSID constraints or sensor tuning regressions that risk `IMX363` `MED-04d` IQ.
- Part C Phase 1 finishes — **stop at the Go/No-Go gate** before writing any `AppleH10CamIn` kernel code (expecting a likely NO-GO unless the user-client ABI is unexpectedly small).

## Result log
- 2026-12-10 11:48 KMV-12/pi [rtr-0050 (CAC565C8)]: Part C Phase 1 report ready on task/KMV-12: NO-GO (94 selectors, 499 ISP_SendCommand firmware RPC callers, proprietary h10_isp_fw.bin/SetFile/CISP ABI)
