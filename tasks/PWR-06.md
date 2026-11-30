# PWR-06: Shutdown and restart from the iOS UI

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/PWR-06` (worktree `~/wt/PWR-06`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 3/5 / 2/5 |
| Estimate | 1 agent-days |
| Phone use | heavy |
| Owner needed | Owner decides what 'Restart' should do (see goal) before testing. |
| Depends on | SYS-05 (related) |
| Overlaps (coordinate) | none |
| Earlier work | in main (xnu/src): patch 1640, 1641 |
| Kernel changes | commits on `task/PWR-06` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-inventory-2026-11-16.md (Power and system)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Never tried. With RAM boot, a restart can't come back into iOS by itself. Safety: the kernel must not auto-drop to fastboot on battery/thermal; a user-requested restart is different but still needs the owner's choice.

## Goal
Slide to power off really powers the phone off (PSCI SYSTEM_OFF / PMIC PS_HOLD); Restart does what the owner chooses (A: reboot to the bootloader so the PC agent can RAM-boot it; B: power off).

## Steps
1. Desk: find our reboot/halt path (IOPMrootDomain -> PE halt/restart -> PSCI) and how ABL sees the reboot reason (the shim presets 'reboot,bootloader').
2. Ask the owner A or B (OWNER ACTION first, before any test).
3. Test power-off once (owner powers back on with the power key, then the agent RAM-boots).

## Done when
Power off works; restart behaves as chosen.

## Result log

- 2026-11-29 22:23 migration: the report below moved here from agent/briefs/2026-11-26/results/PWR-06.md

### Report


- **Outcome**: done — Slide to Power Off cleanly shuts down the phone (`sweet_efs` vnode teardown + `/` unmount + PM8150 `PON_SHUTDOWN` + `PSCI_SYSTEM_OFF`), and UI Restart reboots to fastboot (`kern.sweet_reboot_fastboot=1`, toggleable to `0` for normal `boot_a` reboot). Promoted in `rint1129p1c` and flashed to `boot_a`.

#### Owner Decision
- **iOS UI Restart (`kPERestartCPU`)**: reboot into **fastboot** for now (`kern.sweet_reboot_fastboot=1`, default), switching to normal PC-less reboot into `boot_a` (`kern.sweet_reboot_fastboot=0` / boot-arg `sweetrebootfb=0`) later.
- **iOS UI Power Off (`kPEHaltCPU`)**: really power off the device (`PON_SHUTDOWN` + `PSCI SYSTEM_OFF`).

#### Changes
- **Branch / commits**: `wq/PWR-06` (local only, from `int-1129` @ `69451a29d4`), commits `301ef3aa`, `cd1ae4b1`, `fa41475a`; merged into `int-1129-p1` @ `73e73f4708`.
- **Bundle**: `agent/stage/wq-PWR-06.bundle` (and `agent/stage/int-1129-p1.bundle`)
- **Kernel patches**:
  - `xnu/patches/1640-redfin-halt-restart.patch` (`bsd/dev/sweet_spmi.c`, `iokit/Kernel/arm/SweetPlatformExpert.cpp`):
    - Wires `PE_halt_restart = sweet_halt_restart` in `SweetPlatformExpert::start()`.
    - `kPEHaltCPU` / `kPEUPSDelayHaltCPU`: clears `PON_SOFT_RB_SPARE` (`0x00`) + `IMEM_RESTART_REASON` (`0`) and programs PM8150 `PON_PS_HOLD_RESET_CTL` (`0:0x085a`) = `PON_SHUTDOWN` (`0x04`) **before** invoking `PSCI_SYSTEM_OFF` (`0x84000008`), with `PS_HOLD` (`0x0c264000`) low fallback.
    - `kPERestartCPU`: checks `kern.sweet_reboot_fastboot` (default `1`, boot-arg `sweetrebootfb`): `1` sets `PON_REASON_BOOTLOADER` + `IMEM_RESTART_REASON` → fastboot; `0` clears both → normal `boot_a` reboot, then calls `PSCI_SYSTEM_RESET` (`0x84000009`).
    - `kPEPanicRestartCPU` / `kPEPanicRestartCPUNoCallouts`: always keeps fastboot cookie and resets via `PSCI_SYSTEM_RESET`.
  - `xnu/patches/1641-redfin-efs-shutdown-unmount.patch` (`bsd/dev/sweet_efs.c`, `bsd/kern/kern_shutdown.c`):
    - Fixes root unmount hang (`unmount(0) /` stalling in `vnode_drain()`) caused by `sweet_efs.c` holding `v_iocount` on `/var/local/fw/rmtfs/*`. Adds `sweet_efs_shutdown()` to wake `efs_thread` and call `tftp_reset_all()` + `rmtfs_close_all()` before `sync()` / `vfs_unmountall()`.
- **Build / image**: `builds/xnu/int-1129-p1-73e73f4708` (`ISA check ok`, sha256 `eedbd8ed...`), `rint1129p1c/redfin-rint1129p1c.img` (`9f40f7b7...`, `kern.uuid B1442C30-DA50-37F0-88DB-99E3E8741EC6`).
- **Promotion**: `privr-pm:state/redfin.toml` (`5b83ee3f`), `agent/cycle-base.txt` → `rint1129p1c`, and flashed to `boot_a` per owner direction.

#### Verification
- `rint1129p1b` verified `sweet_efs_shutdown()` (`SWEET EFS: shutdown: closed all EFS/TFTP vnodes`) and clean HFS+ root unmount (`hfs: unmount initiated on iOSRoot on device b(1, 0)`).
- `rint1129p1c` (`PON_SHUTDOWN` before `PSCI_SYSTEM_OFF`): owner confirmed live **Slide to Power Off** powers the phone off cleanly.
- `kern.sweet_reboot_fastboot = 1` verified live; `kPEPanicRestartCPU` resets cleanly to fastboot after `1327` netlog + `1400` UFS crash flush.

#### Leftovers on the Phone
- None (`rint1129p1c` promoted and flashed to `boot_a`).
- **NEEDS GEMINI**: none.
- **OWNER ACTION**: none.
