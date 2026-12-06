# KMV-07: Native APFS f_fstypename override in kernel (retire fstypeovr and FPAPFS.dylib)

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/KMV-07` (worktree `~/wt/KMV-07`) |
| Priority | tier 2 of 4 |
| Category | Userland -> kernel |
| Value / complexity | 3/5 (removes a boot-time launchd daemon + fileproviderd restart race in a few lines of XNU) / 1/5 |
| Phone use | light (one RAM boot + Files app / Storage smoke check) |
| Owner needed | no (owner OK only when retiring files from the phone manifest) |
| Depends on | nothing |
| Related | KMV-08 |
| Kernel changes | commits on `task/KMV-07` in `xnu/src` (`bsd/vfs/` / `bsd/sweet_hfs/`) |

## Problem

From the 2026-12-06 kernel-completeness audit (`main` `82ba1b25`):
- `xnu/src/bsd/sweet_hfs/core/hfs_readwrite.c:1669` already implements APFS `'J'` `fsctl` compatibility for FileProvider processes, and `xnu/src/bsd/vfs/vfs_syscalls.c:3526` already honours `mp->fstypename_override` in `statfs`/`fstatfs`.
- Yet iOS still relies on a custom boot launchd job `org.iosonpixel.fstypeovr` (`/var/local/bin/fstypeovr apfs / -r fileproviderd`) that calls `fsctl("/", FSIOC_SET_FSTYPENAME_OVERRIDE, "apfs")` from userland after boot and sends `SIGTERM` to `fileproviderd` to work around processes that ran `statfs("/")` before the override took effect.
- A leftover unused interposer `/var/local/lib/FPAPFS.dylib` also remains on disk in `state/redfin.toml`.

## Goal

Set `mp->fstypename_override = "apfs"` natively inside XNU when mounting `ufsroot0` as `/` (gated by a boot-arg/sysctl, default on once verified), so every process sees `"apfs"` from PID 1 onward with zero launchd job and zero `fileproviderd` restart race; remove `org.iosonpixel.fstypeovr` from `launchd.plist` and retire `/var/local/bin/fstypeovr` and `/var/local/lib/FPAPFS.dylib`.

## Steps

1. Inspect `FSIOC_SET_FSTYPENAME_OVERRIDE` in `xnu/src/bsd/vfs/vfs_syscalls.c` and the root mount path (`vfs_mountroot` / `sweet_hfs` mount hook) to verify when `mp->fstypename_override` is safe to set without breaking early HFS+ mount / `fsck` / `launchd` checks.
2. Set `mp->fstypename_override` to `"apfs"` on root mount under a `kern.sweet_hfs_fstype_apfs` switch (default `1`, boot-arg `sweethfsapfs` or dedicated opt-out `0`).
3. Verify on a RAM boot with `org.iosonpixel.fstypeovr` disabled/removed: `statfs("/")` reports `"apfs"` immediately, `fileproviderd` runs cleanly without restart, Files > On My iPhone and Settings > iPhone Storage work, and no new CRASH lines appear.
4. Remove `org.iosonpixel.fstypeovr` from `/System/Library/xpc/launchd.plist` and move `/var/local/bin/fstypeovr` and `/var/local/lib/FPAPFS.dylib` to `[[retired]]` in `state/redfin.toml`.

## Done when

`statfs("/")` reports `"apfs"` natively from boot with `org.iosonpixel.fstypeovr` removed, Files / iPhone Storage / `fileproviderd` verified on a RAM boot, and `fstypeovr` + `FPAPFS.dylib` retired in `state/redfin.toml`.

## Stop and report if

Early boot (`launchd`, `keybagd`, `apfs_iosd`, or HFS+ mount/remount-rw) behaves differently when `f_fstypename` is `"apfs"` before userland starts.

## Result log
