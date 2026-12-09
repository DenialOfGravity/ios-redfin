# KMV-02: Move the fingerprint / QSEECOM path into the kernel

| | |
|---|---|
| State | doing |
| Owner | KMV-02/claude |
| Branch | `task/KMV-02` (worktree `~/wt/KMV-02`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Userland -> kernel |
| Value / complexity | 3/5 / 4/5 |
| Estimate | 5-7 agent-days |
| Phone use | heavy |
| Owner needed | Re-enrol a finger at the end if the template store has to move. |
| Depends on | nothing |
| Overlaps (coordinate) | Touch ID baseline (must not regress) |
| Kernel changes | commits on `task/KMV-02` in `xnu/src` |

## Read
- claude/redfin-status-2026-11-18-touchid-baseline.md
- PF/logs/research/touchid-integration-2026-11-18.md and touchid-persistence-store-2026-11-18.md (on disk; targeted)

## Where it stands (2026-11-26; verify on the phone before relying on it)
**2026-12-09: merged into `main` as work in progress. The task is NOT done; work on the fix continues on `task/KMV-02`.**
The in-kernel backend (`sweet_qsee.c`, `sweet_fpcd.c`, SweetMesa kbackend hooks, `kern.sweet_qsee_kernel=1` default) went
into main at `task/KMV-02@ae96d065` (rtr-0020 `71c90958` + manifest/doc commit) on the owner's request so other tasks
build on it. Evidence at merge: rtr-0020 (kern.uuid 6D1EDF17) `verified`; 14 min up, panic 0, CRASH lines only the known
assistantd loop (`pa learnings siri`) plus driverkitd/CacheDeleteExten seen in older boots; Wi-Fi joined, CommCenter
live on NAS QMI, display presenting; `sweetfpcd` absent, catacomb loaded, 0.0 SMCs/s and 0.0 GPIO112 IRQs/s screen-off
idle (rtr-0019/0020 checkpoints). The main manifest now carries the early-exit sweetfpcd (`task_KMV-02-40c3b48f3c`) and
no longer expects a `sweetfpcd` process; boot-arg `sweetqseekernel=0` is the fallback to the userland daemon.

Still open (keep working these on `task/KMV-02`, re-merge each verified fix):
1. The fix in progress: enrolment / registration feel and finger-up / finger-down timing (rtr-0018..0020 changes) still
   wait for the owner's hands-on test; keep iterating until enrolment is as quick and reliable as the userland path.
2. Owner checks not yet passed on the in-kernel path: screen-off unlock, lock screen and passcode-pad unlock,
   wrong-finger lockout after 5 + passcode clear, reboot persistence (fids persisted across reboot already seen on rtr-0017).
3. Then retire `com.redfin.sweetfpcd` from `launchd.plist`, decide whether the fallback binary stays, and close the task
   (`pa checkpoint KMV-02 "merged: ..." --state done`) only after items 1-2 pass.

Touch ID works (enrol, unlock, screen-off unlock, lockout, persistence). sweetfpcd (userland) drives the FPC sensor + the TrustZone fingerprint TA through qsee_lib (QSEECOM-like), including RPMB/SFS listener services; still ~88-90 wakeups/s idle after the 6fe11097 fix; launchd KeepAlive quirk (SIGTERM exit 0 = no respawn). Apple's design: the sensor/SEP path is kernel (AppleMesa + SEP) with biometrickitd above it.

Audit update (2026-12-06, `main` `82ba1b25`): after `KMV-01` retired `venusd`, `sweetfpcd` is now **one of the last 2 active userland hardware daemons** (with `fastrpcd`) and **one of the last 2 runtime `/dev/pmem` users** (`phone/qsee/qsee_lib.c` `PMEM_SMC` + `PMEM_ALLOC`). `MobileGestalt` manual `CacheExtra` overrides for `touch-id`/`HasMesa` are already gone (`TEL-13`). Moving QSEECOM + RPMB/SFS listeners + kernel-derived Gatekeeper password (retiring `/var/local/fpc/gk-test.pw`) into XNU behind `SweetMesa.cpp` removes the entire userland fingerprint daemon & `/dev/pmem` dependency (only the iPhone X rootfs UI pieces `libBKDM1.dylib`, `biometrickitd.mesa.plist`, and `SweetTIDUI.m` remain).

## Goal
A kernel driver owns the sensor IRQ/SPI, the QSEECOM channel and the listener services; biometrickitd's path (our SweetMesaBridge) talks to it directly; sweetfpcd retired; idle wakeups from this path ~0.

## Steps
1. Inventory sweetfpcd + qsee_lib: TA load, command buffers, listeners (RPMB, SFS/file), finger-detect wait, enrol/match flows.
2. Design: which parts go to kernel (IRQ wait, SCM calls, listener servicing) and whether the TA command marshalling can stay in a thin library inside the bridge. Write it in the result before coding.
3. Never change the persisted template store format or the gatekeeper state without owner OK.
4. Regression: enrol a new finger? NO: use the existing enrolment; unlock from lock screen, passcode pad, screen-off; wrong-finger lockout after 5; reboot persistence.

## Done when
All Touch ID checks pass with sweetfpcd absent; wakeups measured.

## Stop and report if
Any TA error that could corrupt RPMB/SFS state: stop.

## Result log

### 2026-12-09 — Step 1 & 2: Inventory & Kernel Architecture Design

#### Inventory (`sweetfpcd` + `phone/qsee/` + XNU)
- `phone/qsee/` (`qsee_lib.c` 1118 L, `qsee_lsnr.inc` 1667 L, `qsee_gk.c` 303 L, `qsee_wl.c`):
  - Uses `/dev/pmem` (`PMEM_SMC` + `PMEM_ALLOC`, all `below4g = 0` — standard `kmem_alloc_contig` works for every buffer).
  - Hard SMC whitelist (`qsee_wl`): `APP_LOOKUP`, `APP_START`, `APP_SHUTDOWN`, `SEND_DATA_WL`, `SHMB_CREATE/DELETE`, `LSTNR_REG(_SI)/DEREG/RESP(_WL)/CONT_BLOCKED(_SI)`.
  - Listeners: `0x2000` RPMB (via `kern.sweet_rpmb_xfer`), `10` FS (read-only `/var/local/tz/persist/data` + in-memory `qsee_vfs` for FPC template DB `/data/vendor_de/0/fpdata`), `11` TIME.
  - Gatekeeper/KM: only `0x200`, `0x205`, `0x1002` (UID `0x7e000001`, handle `/var/local/tz/gk/handle-7e000001`, pw `/var/local/fpc/gk-test.pw`, RPMB writes only on GK blocks `1642..1689` during `gk_verify` at `kern.sweet_rpmb=2`).
- `phone/fpc/sweetfpcd.c` (2511 L):
  - Connects to `SweetMesaBridge` (`WAIT`/`REPLY`/`EVENT`/`STATE`), runs `capture_thread` + `ta_worker`, polls `kern.sweet_fpc_wait`/`wait_edge`, calls `fpc_send64` for sensor/bio/catacomb/enrol/match/wakedet/prematch.
- XNU already has:
  - `sweet_pmem.c`: `void sweet_smc(uint64_t x[8])`.
  - `sweet_ufs.c`: `sysctl_sweet_rpmb_xfer` + `rpmb_query_locked()` (RPMB W-LUN `0xC4`).
  - `sweet_fpc.c`: GPIO16 reset + GPIO112 interrupt (`kern.sweet_fpc_wait`, `kern.sweet_fpc_wait_edge`).
  - `SweetMesa.cpp` (4110 L): full `AppleMesaSEPDriver` / `AppleBiometricServices` persona, catacomb state machine, lockout, InBioUnlock, screen-off wake, and `SweetMesaBridge`.

#### Kernel Architecture Design
Move **QSEECOM + Listeners + FPC TA engine** completely into XNU (retiring `sweetfpcd` and eliminating the last `/dev/pmem` runtime user, dropping idle wakeups to ~0, and providing a shared in-kernel QSEECOM service for `SYS-07` `SweetKeyStore`):

1. **Export existing kernel helpers** (`sweet_ufs.c`, `sweet_fpc.c`):
   - `sweet_ufs.c`: `sweet_rpmb_info_kern()` and `sweet_rpmb_xfer_kern()` sharing the exact same `sweet_ufs_lock`, frame filter, and `kern.sweet_rpmb` mode checks (key programming always refused; writes refused unless mode 2).
   - `sweet_fpc.c`: `sweet_fpc_wait_kern(int ms)`, `sweet_fpc_wait_edge_kern(int ms)` (0 = kick), `sweet_fpc_irq_count_kern()`, `sweet_fpc_level_kern()`.
2. **New `xnu/src/bsd/dev/sweet_qsee.c` + `sweet_qsee.h`** (shared in-kernel QSEECOM + Listeners + KM/GK):
   - Single kernel mutex `qsee_lock` (QSEE 5.2 Phase-2 reentrancy rule; shared by `SweetMesa` and future `SYS-07` `SweetKeyStore`).
   - `kmem_alloc_contig` + `flush_dcache64` + SHMBridge (zero `/dev/pmem`).
   - Hard SMC whitelist identical to `qsee_wl.c`.
   - `APP_LOOKUP` / `APP_START` (reads `/var/local/fpc/ta/fpctzappfingerprint.{mdt,bNN}` via `vnode_open`/`vn_rdwr`) / `APP_SHUTDOWN` / `SEND_DATA_WL` + listener loop (`0x2000` RPMB direct to `sweet_ufs.c`, `10` FS read-only `/var/local/tz/persist/data` + in-memory `sweet_qsee_vfs`, `11` TIME via `clock_get_calendar_microtime`).
   - `sweet_qsee_fpc_send64`, `sweet_qsee_fpc_authorize_enrol` (KM `0x205` + GK `0x1002` preserving existing `/var/local/tz/gk/handle-7e000001` and `/var/local/fpc/gk-test.pw` — zero GK state change), `sweet_qsee_fpc_db_cmd` (in-memory VFS for `SWCT v1` catacomb — zero template format change).
3. **New `xnu/src/bsd/dev/sweet_fpcd.c`** (in-kernel FPC TA engine replacing userland `sweetfpcd`):
   - Controlled by `kern.sweet_qsee_kernel` (RW int; `0` = off so userland `sweetfpcd` can still attach as fallback; `1` = in-kernel backend active; boot-arg `sweetqseekernel=0` pins off).
   - 3 kernel threads (`kfpcd_bridge`, `kfpcd_capture`, `kfpcd_worker`) blocking cleanly on `msleep` / `IOLockSleep` / GPIO112 IRQ (~0 idle wakeups).
   - Implements the exact `smb_req` command table, `OP_ENROL`/`OP_MATCH`/`OP_DETECT`, screen-off `WAKEDET` + `FPCD_WD_PREMATCH`, `io_retry`, `upd_tpl`, and `SWCT v1` catacomb load/store.
   - Diagnostic sysctl `kern.sweet_qsee_state` (RO).
4. **Minimal hook in `xnu/src/iokit/Kernel/arm/SweetMesa.cpp`** (~80 lines):
   - Export `sweet_mesa_kbackend_attach()`, `sweet_mesa_kbackend_detach()`, `sweet_mesa_kbackend_wait()`, `sweet_mesa_kbackend_reply()`, `sweet_mesa_kbackend_event()` wrapping the existing `gM` / `gBridgeClients` / `slot` / `posted` / `bridge_event` paths so all 4,110 lines of `SweetMesa.cpp` work unchanged.
   - Hook `sweet_touchid_init()` (`sweettouchid=1`) to start `sweet_fpcd_kset(1)` when `kern.sweet_qsee_kernel != 0`.

### 2026-12-09 — Boot & Idle Verification (`rtr-0014`, `task/KMV-02@0edbc06a`) — Pending Owner Hand Test
- **Kernel (`0edbc06a`)**: Built clean (`ISA check ok`, 9 s) with `sweet_qsee.{h,c}`, `sweet_fpcd.c`, and direct kernel hooks in `sweet_ufs.c`, `sweet_fpc.c`, `SweetMesa.cpp`; `phone/fpc/sweetfpcd.c` exits `0` when `kern.sweet_qsee_kernel != 0` (staged via `pa overlay KMV-02`).
- **Boot & live checks (`rtr-0014`, `verified`)**:
  - `SWEET QSEE: load fpctzappfingerprint: SUCCESS app id 4 (8 segs, 816579 bytes)`
  - `SWEET MESA: kfpcd attached in-kernel backend (bridge_clients=1)`
  - `SWEET KFPCD: catacomb LOADED user=501 fids=1 dbid=0xf3f4c625037d9e78` (`biometrickitd cmd 66 GetIdentitiesList -> 0x0 out 20`)
  - `psx`: `sweetfpcd` **absent** (`securityd`, `biometrickitd`, `keybagd` running; 0 userland `/dev/pmem` runtime users from Touch ID).
  - **10 s idle measurement** (`op=3`, screen-off detect armed): `smcs: 50 -> 50` (**0.0/s**), `gpio112 irqs: 27 -> 27` (**0.0/s**), `lsnr=5`, `errs=0`.
- **Still open (waiting for owner hands-on verification)**:
  1. Screen-off Touch ID unlock (existing enrolled finger).
  2. Lock screen & passcode pad Touch ID unlock.
  3. Wrong-finger lockout after 5 attempts + passcode clear.
  4. Reboot persistence, then retire `com.redfin.sweetfpcd` from `launchd.plist`, update `state/redfin.toml` & `docs/devices/redfin.md`, and merge `task/KMV-02` to `main`.
- 2026-12-09 18:25 KMV-02/gemini [rtr-0014 (CD376B41)]: rtr-0014 (0edbc06a) verified: in-kernel QSEECOM+FPC TA online (appid=4, catacomb fids=1 loaded, sweetfpcd absent, 0.0 SMCs/s & 0.0 IRQs/s idle); pending owner hands-on Touch ID test before retiring launchd job and merging
- 2026-12-09 20:04 KMV-02/gemini [rtr-0015 (94A1E7E5)]: rtr-0015 (c89450aa, kern.uuid 94A1E7E5) verified: fixed (1) enrol RPMB write refusal by scoping sweet_rpmb_set_mode_kern(2->prev) around gk_verify_locked in sweet_qsee.c, and (2) kfpcd run_match/prematch_attempt returning on TA no-match (ist==0, tres==0, fid==0) + added finger-lift up_seq tracking and FPCD_MM_EXTEND support; pending owner re-test of enrol + 5x lockout
- 2026-12-09 20:17 KMV-02/gemini [rtr-0016 (BEAC8801)]: rtr-0016 (b0888ca4, kern.uuid BEAC8801) verified: fixed hal_wait cb->idle in cmd 3 (150ms FPCD_UP_MS) so finger lift increments up_seq reliably for lockout & phase-2 extend-enrolment; gated run_enrol samples per touch, fixed est==5 sample count & cap_retry filtering; pending owner re-test
- 2026-12-09 20:33 KMV-02/gemini [rtr-0017 (5ACAABC3)]: rtr-0017 (056dc9c2, kern.uuid 5ACAABC3) verified: fixed cmd 69 EnableBackgroundFdet clobbering OP_MATCH (root cause of screen-on lock screen ignoring taps) + full 5-file kernel audit (prematch same-touch/cov/-6 retry, dynamic 50ms/2000ms finger-up slices, bio_update_template moved after match delivery, io_retry on -6, stray enrol fid cleanup, JOB_ENROL_BEGIN gen check, RPMB/FS overflow bounds, root 0600 check on gk-test.pw, clean stop wakeup & locking); verified fids=2 persisted across reboot, 0.0 SMCs/s & 0.0 IRQs/s idle, op=2 on lock screen wake, sweetfpcd absent; pending final owner re-test before retiring launchd job & merging
- 2026-12-09 20:43 KMV-02/gemini [rtr-0018 (9B9B6A68)]: rtr-0018 (b7d7aea0, kern.uuid 9B9B6A68) verified: removed redundant same_touch gate in run_enrol (matching userland) and tightened finger-up detection from 120ms/50ms (~180ms actual) to 90ms/30ms (~95ms actual) for snappy enrolment; pending owner quick re-check before retiring launchd job & merging
- 2026-12-09 21:10 local [rtr-0019 (28205962)]: rtr-0019 (03917020, kern.uuid 28205962) verified: disabled mid-scan cb->idle and wait_edge during active cmd 3 captures (only enabled in cmd 2 or idle early-wake cmd 3), aligned cmd 2 FingerOff to 60ms (eliminating 60-103ms same_touch dead zone), removed 40ms sleep on same_touch drop, and added touch-only capture/enrol/identify diagnostics. Confirmed 0.0 SMCs/s (43->43) & 0.0 IRQs/s (19->19) screen-off idle, ids=4, errs=0, op=2 on wake. Awaiting owner registration feel test.
- 2026-12-09 21:29 local [rtr-0020 (6D1EDF17)]: rtr-0020 (71c90958, kern.uuid 6D1EDF17) verified: fixed hardware g10/2=wait_for_finger_up and g10/3=wait_for_finger_down semantics (hardware-true FINGER_OFF on cmd 2+1 and FINGER_ON on cmd 3+4, removed fake cap_idle timer and 60ms IRQ discard window so fast release+repress after long holds captures immediately), and counted FPC enrol code 5 (progress + vendor 1000, remaining decremented) as ENROL_PROGRESS instead of ImageRejected. Confirmed 0.0 SMCs/s (43->43) & 0.0 IRQs/s (19->19) screen-off idle, ids=3, errs=0, op=2 on wake. Awaiting owner test.
- 2026-12-09 21:40 KMV-02/claude [rtr-0020 (6D1EDF17)]: merged into main as WORK IN PROGRESS (a4081668, task/KMV-02@ae96d065; rtr-0020 verified, smoke ok): in-kernel QSEECOM+FPC backend is now main default. Task stays doing: enrolment/finger-up fix continues on task/KMV-02, owner Touch ID checks (screen-off, lock screen, 5x lockout, reboot) still open, then retire launchd job and close.
