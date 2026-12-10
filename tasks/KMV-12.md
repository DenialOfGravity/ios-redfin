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

### Report: Part C Phase 1 Desk Research & Go/No-Go on `AppleH10CamIn` (2026-12-10)

Inspected iOS 16.7 `d22ap` `CMCapture.framework/CMCapture` and `/System/Library/MediaCapture/H10ISP.mediacapture` (4.98 MB, 7,133 symbols) + `H10ISPServices.framework` from the reference dyld shared cache (`apple-ref/16.7/dsc`).

#### 1. `CMCapture` Plugin Dispatch & `AppleH10CamIn` IORegistry Contract

- **Plugin discovery (`CMCapture` `_FigCaptureGetCaptureDeviceCreateFunction` -> `_fcc_loadCaptureServiceNamed`):**
  - Iterates a 4-entry table (`AppleH13CamIn` -> `H13ISP.mediacapture`, `AppleH10CamIn` -> `H10ISP.mediacapture`, `AppleH9CamIn` -> `H9ISP.mediacapture`, `AppleH6CamIn` -> `H6ISP.mediacapture`).
  - Probes `IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(service))`, then `dlopen`s the matching plugin and resolves `dlsym("H10ISPCaptureDeviceCreate")`. Only `H10ISP.mediacapture` ships in the `d22ap` iOS 16.7 DSC.
- **IORegistry matching & properties (`H10ISP.mediacapture`):**
  - `H10ISPDeviceController::SetupDeviceController()` registers `IOServiceAddMatchingNotification("IOServiceMatched", IOServiceMatching("AppleH10CamIn"))` and `IOServiceAddInterestNotification("IOGeneralInterest")` on arrival.
  - `H10ISPDevice::H10ISPDeviceOpen()` opens the user client with `IOServiceOpen(service, mach_task_self(), /*type=*/0x2a, &conn)` followed by `sel 3` (open handshake) and `sel 38` (`ISP_GetVersion`).
  - `H10ISPDevice::H10ISPDevice()` queries `IORegistryEntrySearchCFProperty(service, "IOService", CFSTR("sensor-type"), ..., kIORegistryIterateRecursively | kIORegistryIterateParents)` (1-byte platform index indexing a 33-entry `h10ispPlatformInfo` table of `0x378`-byte platform records).
  - Additional IORegistry queries hit `AppleARMPE` (`IOPlatformSerialNumber`, `multi-camera-cal-wide`, `multi-camera-cal-swide`, Savage/Yonkers/Pearl/PDE/FDR calibration properties) plus strobe properties (`getCameraStrobeMaxLoad`, `getExternalStrobeAttached`).

#### 2. `AppleH10CamInUserClient` External-Method Surface (94 Selectors, `0..93`)

Full disassembly sweep across all `IOConnectCall*` sites in `H10ISP.mediacapture` found **94 distinct numeric selectors (`0..93`, 107 call sites)**:

| Selector(s) | Call Type | Representative Methods / Semantics |
|---|---|---|
| `3`, `4`, `5` | Scalar | `H10ISPDeviceOpen`, `H10ISPDeviceClose`, `ISP_IsPowered` |
| `6` | **Async** | `ISP_SendBuffers(H10ISPSendBufferArgsStruct*, count, ...)` (`0x38`-byte descriptor per buffer) |
| `7`, `9`, `26`, `40`, `55`, `61`, `62`, `76`, `79` | Scalar | Firmware/data loading (`LoadFirmwareBinary`, `ISP_LoadFirmware`, `ISP_ForgetFirmware`, `ISP_IsFirmwareLoaded`, `ISP_LoadDataFile`, `ISP_EnableFirmwareChannels`, `ISP_SetFirmwareBootArg`) |
| `8`, `11`, `12`, `21`, `52`, `53`, `58`, `59` | Scalar | Power & streaming lifecycle (`ISP_PowerOnCamera`, `ISP_PowerOffCamera`, `ISP_EnableSensorPower`, `ISP_ReserveChannel`, `ISP_ReleaseChannel`, `StartCamera`, `StopCamera`) |
| **`10`** | **Scalar (4 in)** | **`ISP_SendCommand(bufPtr, size, channel, timeout)` — invoked from 499 unique functions across 573 call sites!** |
| `13`, `14`, `15`, `31`, `38`, `39` | Struct / Method / Scalar | Introspection (`ISP_GetCameraTime`, `ISP_GetModuleParams` [`0x698` B], `ISP_GetCameraStatus`, `ISP_GetSensorConfigInfo` [`0xa0` B `sCIspCameraConfig`], `ISP_GetVersion`, `ISP_GetNumChannels`) |
| `18`, `19`, `23`, `24`, `41`, `42` | Struct / Async | Offline ISP processing (`ISP_ProcessRawImagePrepare`/`Go`, `ISP_DetectFaces`, `ISP_OfflineDRC`, `ISP_GeneralProcess`/`Generic`) |
| `20`, `60` | Scalar | SetFile access (`ISP_GetSetfileSize`, `ISP_CopySetfile`) |
| `43`–`46`, `50` | Async | Bidirectional firmware work-processor RPC (`ISP_Register/Unregister/Get/Complete/ReleaseFirmwareWorkProcessor*`: `PDAFProcessX1..X4`, `BlurM`, `GMCProcessor`, `RPCFileInfo/Read/Write`) |
| `25`, `28`–`30`, `32`, `35`, `37`, `47`–`49`, `56`, `57`, `63`, `64`, `77`, `78`, `89`, `91` | Scalar / Struct | Clocks, DART cache/flush, MIPI/charge-pump/pixclk frequency selection, PPM, multi-cam sessions, memory pool IDs |
| `0`–`2`, `55`, `65`, `67`–`69`, `72`–`75`, `80`–`88`, `90`, `92`, `93` | Scalar / Method / Struct | Savage/Yonkers fusing, SPMI reg/device R/W, Pearl Face ID projector/stats, Jasper/LiDAR clock banks & stats, front-cam display offset |

#### 3. Frame Transport & Proprietary ISPCPU Firmware / Calibration Contract

- **Buffer & notification transport:** `H10ISP.mediacapture` imports **zero** `IOConnectMapMemory` or `IODataQueue` symbols. Instead, `H10ISPFrameReceiver::addIODispatcherToRunLoop()` creates a Mach receive port via `IOCreateReceivePort(0x39)` dispatched through `IODispatchCalloutFromMessage` on a `CFRunLoop`. `ISP_SendBuffers` (`sel 6`, `IOConnectCallAsyncMethod`) enqueues `IOSurface`-backed `0x38`-byte buffer descriptors (including Apple HTPC tile-compression plane metadata) mapped via kernel DART, and receives frame completions + embedded binary ISP metadata blocks (`ProcessFrameMetadata`) via Mach async notifications.
- **Opaque ISPCPU firmware RPC (`sel 10`, `ISP_SendCommand`):** `AppleH10CamIn` is a thin DART/power/mailbox proxy in front of Apple's proprietary ARM64 ISPCPU coprocessor running `h10_isp_fw.bin`. Almost the entire camera control plane — AE, AF, AWB, LSC, OIS, PDAF, distortion tables, exposure/still bracketing, HDR, still/video/RAW tap setup, strobe, and per-frame metadata — travels as undocumented variable-layout binary `CISP` / `sCIspCmd*` structs passed by user virtual pointer through `sel 10` across **499 unique caller functions (573 call sites)**.
- **Proprietary firmware, SetFile & calibration blobs:** `ISP_LoadFirmware()` / `LoadFirmwareBinary()` expect `/usr/local/share/firmware/isp/h10_isp_fw.bin` (and CTRR-locked kernel firmware state), sensor-specific binary SetFiles (`cam%dsetfile.dat` and 50+ `XXXX_XXXX.dat` tuning tables read back via `ISP_GetSetfileSize`/`ISP_CopySetfile`), `ISPUnitInfo.plist`, `ispane.afpp`, and FDR/NVM per-module calibration blobs (`FCCl`, Pearl/Jasper/Savage/Yonkers).

#### 4. Go/No-Go Verdict: **NO-GO on Part C**

Emulating `AppleH10CamIn` on SM7250 is **not** a thin kernel HAL: it requires implementing 94 external-method selectors, `0x698`-byte module / `0xa0`-byte sensor-config / `0x38`-byte buffer ABI structs, binary SetFile generation, bidirectional `H10ISPFirmwareWorkProcessor` RPC, and — decisively — **re-implementing an entire virtual Apple H10 ISPCPU firmware** covering 499 `ISP_SendCommand` (`sel 10`) binary command handlers and opaque per-frame binary metadata layouts parsed by `H10ISP.mediacapture`.

- **Decision:** Close **Part C as NO-GO** (same disposition as `AppleAVE2`, `AppleJPEGDriver`, and stock `BlueTool`). Keep the userspace `FigCaptureDevice` camera shim (which shrinks significantly once Part B retires `camera_isp.c` onto kernel Titan IFE+IPE and `KMV-09` retires audio/haptics/`vtvenc` from `RedwoodAudio`). **Stopped at the Part C Go/No-Go gate; zero `AppleH10CamIn` code written.**

- 2026-12-10 11:48 KMV-12/pi [rtr-0050 (CAC565C8)]: Part C Phase 1 report ready on task/KMV-12: NO-GO (94 selectors, 499 ISP_SendCommand firmware RPC callers, proprietary h10_isp_fw.bin/SetFile/CISP ABI)
- 2026-12-10 12:58 WAVE1-INT/pi [rtr-0055 (480D9DB8)]: merged Part C Phase 1 report: task/KMV-12 (79320f1a) into main (bf6a9bc0) — AppleH10CamIn closed NO-GO (94 selectors, 499 ISP_SendCommand callers). Parts A (FPC/GK cleanup) and B (front/UW HW IFE+IPE) remain todo.
