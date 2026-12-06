# KMV-10: Remove dead SweetFPS.dylib hooks (SweetCell/SweetCT/SweetPIN, SweetHUD boot-apply spawn)

| | |
|---|---|
| State | todo |
| Owner | unassigned |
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
