# KMV-03: fastrpcd audit (ADSP FastRPC)

| | |
|---|---|
| State | done |
| Owner | KMV-03/mcp |
| Branch | `task/KMV-03` (worktree `~/wt/KMV-03`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Userland -> kernel |
| Value / complexity | 2/5 / 2/5 |
| Estimate | 1 (audit) agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | SEN-01, LOC-03, MED-06 |
| Kernel changes | commits on `task/KMV-03` in `xnu/src` |

## Read
- ctx running (fastrpcd build ref)
- ctx find fastrpc

## Where it stands (2026-11-26; verify on the phone before relying on it)
Audit update (2026-12-06, `main` `82ba1b25`): after `KMV-01` retired `venusd`, `fastrpcd` is now **one of the last 2 active userland hardware daemons** (with `sweetfpcd`) and **one of the last 2 runtime `/dev/pmem` users** (`phone/fastrpc/transport.c:687`).
- **Who uses it:** `phone/fastrpc/fastrpcd.c` serves the ADSP sensors PD's `apps_std` file RPCs from `/private/var/local/hexagon` over `/dev/redwood-fastrpc` (`sweet_adsp.c`); without it, the sensors PD dies ~10 s after DSP boot (`sar.cc chre_utils fatal`) and takes down the entire ADSP (breaking audio as well as sensors).
- **Provenance gap:** `/var/local/bin/fastrpcd` in `state/redfin.toml` is still flagged `unknown-binary` (not reproducible from the current toolchain).
- **Recommended kernel path:** implement a small in-kernel read-only `apps_std` VFS listener directly in `xnu/src/bsd/dev/sweet_adsp.c` (using the same VFS read pattern already proven in `sweet_efs.c` / `sweet_mpss.c`) so `fastrpcd` and its `/dev/pmem` dependency can be retired completely.

## Goal
Verify live `fastrpcd` `apps_std` RPC calls on the phone (open/read/stat/readdir only vs write/mmap) and move the `apps_std` listener into `xnu/src/bsd/dev/sweet_adsp.c` (retiring `org.iosonpixel.fastrpcd` and its `/dev/pmem` usage), or document why any call must stay in userland.

## Steps
1. Check its clients (open sockets/devices, logs, which features break when it's stopped for 2 min: audio, sensors, camera?).
2. Report with a recommendation and size.

## Done when
Report.

## Stop and report if
Stopping it only temporarily (restart after).

## Result log
- 2026-12-09 07:50 KMV-03/mcp [rsv05c (68A93C14)]: starting: auditing live fastrpcd RPC traffic and /dev/redwood-fastrpc in sweet_adsp.c to plan in-kernel apps_std listener

### Report (2026-12-09)

- **Live audit (`rsv05c` + 169-boot `/var/local/fastrpcd.log`, 148,724 lines):**
  - Single client (`fastrpcd` on `/dev/redwood-fastrpc`) serving only the ADSP sensors PD (`INIT_ATTACH_SNS`, `pd=2`, SMMU stream `0x1403` / session `3`).
  - **Zero `INIT_MMAP` / `apps_mem` / `munmap` calls across all 169 boots** (`0` unserved handles or RPC errors).
  - **Boot-only burst, zero runtime calls:** ~1,504 listener calls complete in the first few seconds of SEE startup (1.79 s in-kernel vs ~6.6 s in userland), followed by `0` calls for 10+ hours of uptime. Stopping `fastrpcd` (`SIGSTOP`) for 128 s while exercising `avplay` (4K video + audio), `sensd --list` + `sweet_sensors.c` (`25,680` live samples across all 6 sensors + `DeviceMotion`, `0` drops/resets), and `Camera.app` caused zero traffic or regressions.
  - **Write requirement at boot:** `apps_std` is **not** read-only during boot: while parsing `/vendor/etc/sensors/config/*.json`, the sensors PD opens `/mnt/vendor/persist/sensors/registry/registry/../temp.json` (`"w"`), writes 132 chunks (81–512 B), atomically `frename`s 108 registry items into `/mnt/vendor/persist/sensors/registry/registry/*`, and issues 23 `fremove` cleanups (`ENOENT`). `opendir` must also sort `tcs3701*`, `lsm6dsr*`, and `sns_*` ahead of alphabetical rest so CHRE `sar.cc` publishes required sensors before its boot timeout.
- **Kernel & userland implementation (`task/KMV-03` `4a4bf002`..`b38c2725`, merged to `main` `b3f3b1d8`):**
  - `xnu/src/bsd/vfs/vfs_syscalls.c`: added `sweet_vfs_rename()` (`RENAME_NOFOLLOW_ANY`, `UIO_SYSSPACE`) and `sweet_vfs_rmdir()`.
  - `xnu/src/bsd/dev/sweet_adsp.c`: clean-room APSL in-kernel FastRPC reverse-tunnel & `apps_std` VFS listener (`kfrpc_thread`, `kern.sweet_fastrpc_kernel=1` default, boot-arg `sweetfastrpck=0` fallback, `kern.sweet_fastrpc_verbose=0`, `kern.sweet_fastrpc_stats`, `poke f 0` counters). Uses direct `CHANNEL_FASTRPC` GLINK + `fastrpc_smmu_identity(0x1403)` + 64 KiB GPU-pool DMA buffer below 4 GiB (`VM_WIMG_IO`, aligned 64-bit staging, zero `/dev/pmem` usage), starts `adsp=2` directly at `redwood_adsp_init()`, confines paths under `/private/var/local/hexagon` (`O_NOFOLLOW_ANY`), and restricts mutations to `/persist`.
  - `phone/fastrpc/fastrpcd.c`: exits `0` immediately when `kern.sweet_fastrpc_kernel != 0` (`builds/userland/task_KMV-03-4a4bf002d9/fastrpcd`, `sha256 5de8431b68c4...`, replacing the last `unknown-binary` in `state/redfin.toml`; old binary archived in `PF/state/attic/20261209T0955Z-kmv03/fastrpcd`).
  - `state/redfin.toml` & `devices/redfin/device.conf` (`docs/devices/redfin.md`): promoted `[boot]` `rkmv03a` (`builds/xnu/task_KMV-03-8abc953465`, `kern.uuid 93D988E4-5243-3926-82E5-F731482ABC5D`), added `kern.sweet_fastrpc_kernel = 1` / `kern.sweet_fastrpc_verbose = 0` to `[sysctl_expect]`, dropped `[[process]] fastrpcd`, promoted `state/files/kmv03/launchd.plist` (`0dbf61856bfa`, `org.iosonpixel.fastrpcd` removed) and reproducible `/var/local/bin/fastrpcd`.
- **On-device verification (`rtr-0011` `B3C0568E` & `rkmv03a` `93D988E4`, verified):**
  - `kern.sweet_fastrpc_stats`: `kernel=1 active=1 attaches=1 calls=1504 err=0 opens=266 reads=360 writes=132 stats=163 dirs=3 renames=108 unlinks=0 stray=0 last=1:27(0) dma=64KB` (`1510 sent, 1509 answers, 0 dropped, 0 refused`, `SMMU CB8: no fault`).
  - `fastrpcd` process absent (`device closed (pid 0)`), manual `/var/local/bin/fastrpcd` exits `0`, zero FastRPC `/dev/pmem` usage (`sweetfpcd` is now the sole remaining userland hardware daemon & runtime `/dev/pmem` user).
  - `kern.sweet_sensors_ready=6` (`6/6` SEE sensors + `mag_cal`/`gyro_cal` online at `node 5 port 14`), `avplay` 4K + audio `rate 1.0`, `vtdecode --hw require` `300/300` at `253.5 fps`, USB 3.0 SuperSpeed (`spd=SS,lnk=U0/L0`), `nettest` HTTPS `200`, `metal: all on hm`, `panic 0`, `0` new `cs_invalid_page`.
  - `state diff`: `0` boot/sysctl/process/KMV-03 drift (`DRIFT 12 item(s): hash 3, unexpected 9` — pre-existing phone-local `sapd`, `fairplay.bin`, `HakiosMetal.dSYM`, `uiprobe`). Overlay `KMV-03` dropped cleanly; nothing temporary left on the phone.
- 2026-12-09 09:57 KMV-03/mcp [rkmv03a (93D988E4)]: merged: b3f3b1d8 (task/KMV-03 4a4bf002..b38c2725) into main; booted rkmv03a verified (93D988E4, builds/xnu/task_KMV-03-8abc953465). In-kernel FastRPC apps_std VFS listener in sweet_adsp.c (kern.sweet_fastrpc_kernel=1 default, calls=1504 err=0, 64KB GPU-pool DMA, 0 /dev/pmem, 6/6 SEE sensors + audio/video/USB-SS/HTTPS verified); org.iosonpixel.fastrpcd pruned from launchd.plist and /var/local/bin/fastrpcd replaced by reproducible early-exit build (5de8431b68c4, 0 KMV-03 state diff drift, overlay dropped)
