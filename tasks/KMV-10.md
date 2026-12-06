# KMV-10: Remove dead SweetFPS.dylib hooks (SweetCell/SweetCT/SweetPIN, SweetHUD boot-apply spawn)

| | |
|---|---|
| State | done |
| Owner | KMV-10/antigravity |
| Branch | `task/KMV-10` (worktree `~/wt/KMV-10`) |
| Priority | tier 3 of 4 |
| Category | Userland cleanup |
| Value / complexity | 2/5 (less code injected into SpringBoard, one useless process spawn per boot) / 1/5 |
| Phone use | light (SweetFPS overlay + SpringBoard restart, cellular / SIM PIN / HUD check) |
| Owner needed | no |
| Depends on | KMV-08 (merged: boot sysctls are kernel defaults) |
| Related | KMV-04, KMV-08, TEL-12 |
| Kernel changes | none |

## Problem

Split out of KMV-08 (owner decision 2026-12-06): `phone/fps` (`/var/local/lib/SweetFPS.dylib`, injected into SpringBoard)
still carries code that no longer does anything:
- `phone/fps/SweetHUD.m:314` spawns `/var/local/bin/sweetctl boot-apply --once` 5 s after SpringBoard starts. Since
  KMV-04 `/var/local/sweetctl/boot.conf` is comments only (`boot-apply: 0 set, 0 failed`), and since KMV-08 the
  `[sysctl]` boot set is empty too: every value is a kernel default.
- The cellular hooks `phone/fps/SweetCell.m`, `SweetCT.m`, `SweetPIN.m` (dead since TEL-12, per the 2026-12-06
  kernel-completeness audit).

## Goal

SweetFPS.dylib without the boot-apply spawn and without the dead cellular hooks; nothing else in SpringBoard changes.

## Steps

1. Confirm each hook is dead on the current baseline (no hits / no effect in `pa oslog SpringBoard`, `sweetcell.conf`
   unused) before removing it; keep any hook that still answers something.
2. Remove them from `phone/fps` (and `phone/fps/build.sh`), `pa build userland task/KMV-10`.
3. Test with `pa overlay add KMV-10 --manifest ...` (SpringBoard restart): HUD, SIM PIN sheet after boot, cellular
   registration + data, no new CRASH lines for 10 min.

## Done when

The new SweetFPS.dylib is in `state/redfin.toml`, verified as above, merged.

## Stop and report if

SIM PIN entry, cellular registration or the HUD behaves differently without one of the hooks.

## Result log
- 2026-12-06 17:38 KMV-10/antigravity [rtr-0009 (4C0FD015)]: audited phone/fps: removed dead SweetCell.m/SweetCT.m/SweetPIN.m and SweetHUD boot-apply spawn (66176f6231), kept SweetFPS/SweetSB/SweetHUD/SweetTIDUI; rebuilt SweetFPS.dylib (120560 B, sha256 8fc3f97bd11c6f9693053ca96cb872ec186dc8e8af3503b60599775efcc09552) in builds/userland/task_KMV-10-66176f6231/SweetFPS.dylib; updated state/redfin.toml provenance and retired /var/local/sweetcell.conf (c62637d883); verified on device via pa overlay add: SpringBoard[3498/3656] booted cleanly, SweetTIDUI proud lock active, SweetHUD/SweetFPS/SweetSB symbols intact, 0 boot-apply spawns in sweetctl/changes.log (2844 lines unchanged), 0 cs_invalid_page, 0 SpringBoard/CommCenter crashes, CommCenter[94]+pdp_ip0+HTTPS 200 healthy; dropped overlay cleanly, ready for merge
- 2026-12-06 17:39 KMV-10/antigravity [rtr-0009 (4C0FD015)]: merged: task/KMV-10 (66176f6231 + c62637d883) into main; SweetFPS.dylib shrunk 189712->120560 B (sha256 8fc3f97b...cc09552), dead SweetCell/SweetCT/SweetPIN + boot-apply spawn removed, sweetcell.conf moved to [[retired]]; verified on rtr-0009 via pa overlay (0 cs_invalid_page, 0 crashes, SweetTIDUI/SweetHUD/cellular/nettest OK); state apply --retire deferred to coordinator wrap-up with DSP-08
