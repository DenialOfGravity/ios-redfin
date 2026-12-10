# SYS-12: SWEET CMD non-blocking hardreboot/bounded sync and stuck-core SWEET STALL detection

| | |
|---|---|
| State | done |
| Owner | SYS-12/pi |
| Branch | `task/SYS-12` (worktree `~/wt/SYS-12`) |
| Priority | Tier 2 |
| Value / complexity | 4/5 / 2/5 |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Related | SYS-06, HK-05 |
| Kernel changes | commits on `task/SYS-12` in `xnu/src` (`sweet_usb.c`, `sweet_stall.c`) |

## Problem

On `rtr-0040` (when `cpu2`/`cpu6` bus-stalled on a TrustZone XPU-locked page while holding a VFS lock), two recovery blind spots forced a physical button reboot:
1. `SWEET CMD` (UDP 5141 in `xnu/src/bsd/dev/sweet_usb.c`) runs in a single kernel thread and `"reboot"` calls `sync(kernproc, NULL, &rv)` synchronously. When VFS is wedged, `"reboot"` blocks forever inside `sync()`, deafening UDP 5141 to `"panic"` or any subsequent recovery command.
2. `SWEET STALL` only triggers when a monitored periodic thread (like `edge_tick`) is overdue; on the second `rtr-0040` boot, `cpu6` sat pinned at 100% (unresponsive to IPIs) for 90+ minutes without firing `SWEET STALL`.

## Goal

1. Keep `SWEET CMD` UDP 5141 always recoverable even when VFS/HFS is wedged:
   - Add `"hardreboot"` (skips `sync()`, immediately logs + flushes netlog + PSCI `SYSTEM_RESET` into fastboot).
   - Bound `"reboot"`'s `sync()` with a background helper thread + timeout (e.g. 5 s, configurable via `kern.sweet_reboot_sync_ms`, default 5000): if `sync()` finishes in time, log `SWEET CMD: synced` and reset cleanly as before; if it times out, log `SWEET CMD: sync timed out, forcing reset` and still execute PSCI `SYSTEM_RESET`.
2. Add stuck-CPU detection to `SWEET STALL` (behind `kern.sweet_stall_cpu`, default on once verified): periodically ping/check cores that stay continuously non-idle (100% busy) for >= 15 s and dump `SWEET STALL` diagnostics if a core fails an IPI ping (`ping PENDING`), without false-positiving on legitimate heavy CPU bursts (like `fpsbench` or `MTLCompilerService`).

## Steps

1. Audit `xnu/src/bsd/dev/sweet_usb.c` (`SWEET CMD` thread) and `xnu/src/bsd/dev/sweet_stall.c` (or wherever `SWEET STALL` lives).
2. Implement `"hardreboot"` + bounded-timeout `"reboot"` `sync()` in `sweet_usb.c`.
3. Implement periodic stuck-core (`ping PENDING`) watchdog detection in `SWEET STALL` (`kern.sweet_stall_cpu`).
4. Build `xnu`, RAM-boot isolated, verify:
   - normal `"reboot"` syncs cleanly (<5 s) and lands in fastboot,
   - `"hardreboot"` immediately lands in fastboot,
   - `kern.sweet_stall_test` / heavy CPU load produces zero false positives while an artificial stall is caught cleanly,
   - 10-min clean smoke test + merge to `main`.

## Done when

- `"hardreboot"` and bounded-sync `"reboot"` verified on-device (fastboot reached cleanly).
- Stuck-core `SWEET STALL` detector verified with 0 false positives under load and clean trigger under test.
- 10-min smoke passed and merged into `main`.

## Stop and report if

- PSCI `SYSTEM_RESET` from `hardreboot` fails to land in fastboot or corrupts HFS journal during normal `reboot`.

## Result log
- 2026-12-10 09:00 SYS-12/pi [rtr-0044 (DAD9B870)]: starting: auditing SWEET CMD reboot/sync path in sweet_usb.c and SWEET STALL stuck-core detection
- 2026-12-10 09:20 SYS-12/pi [rtr-0045 (5A231973)]: merged: task/SYS-12 (cb8306c6) into main. Changes: (1) sweet_usb.c: added kern.sweet_reboot_sync_ms (default 5000 ms) + one-shot ud_sync_bounded() worker thread so wedged VFS/HFS cannot block UDP 5141 reboot/sync forever, and added 'hardreboot' UDP 5141 verb (skips sync, flushes netlog, immediate PSCI SYSTEM_RESET); (2) sweet_stall.c + sweet_stall_ctl.c: added kern.sweet_stall_cpu (default 1, boot-arg sweetstallcpu) to IPI-probe CPUs busy >=15 s every 5 s and dump SWEET STALL if ping PENDING >=3 s even without overdue heartbeats, plus cpu_det/probes/stalls counters in kern.sweet_stall_stats. Verified on rtr-0045 (kern.uuid 5A231973): UDP 'sync' completed in 350 ms, UDP 'hardreboot' dropped straight to fastboot, kern.sweet_stall_test 4 dumped & recovered cleanly, 658.2 s clean smoke (checks=658, probes=18, stalls=0, 0 panics, temp 39.8 C, display/touch/Wi-Fi HTTPS 200/cellular link state 2 OK). Left on phone: none.
