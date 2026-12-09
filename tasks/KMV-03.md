# KMV-03: fastrpcd audit (ADSP FastRPC)

| | |
|---|---|
| State | doing |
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
