# KMV-07: Native APFS f_fstypename override in kernel (retire fstypeovr and FPAPFS.dylib)

| | |
|---|---|
| State | done |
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
- 2026-12-06 16:07 KMV-07/claude [rtr-0009 (4C0FD015)]: merged: 1dc765dc (task/KMV-07 70d1435c..bb9cdde5) into main; baseline rtr-0009 promoted (2c43c209, kern.uuid 4C0FD015, kernel = main xnu/src d5ca8056). Kernel: vfs_mountroot sets the HFS+ root f_fstypename override to apfs (kern.sweet_hfs_fstype_apfs 1/0 at runtime, boot-arg sweetrootapfs=0 off) and, on a rw root, mounts it noatime as /dev/ufsroot0 itself: with apfs from mountroot launchd mount -P 1 no longer runs mount_hfs -u (stop condition hit on rtr-0004: root_device on / without noatime, MKB 0x480d000; owner OK to continue with the kernel fix). Verified rtr-0005 and rtr-0009: klog [44.040] SWEET HFS: root f_fstypename hfs -> apfs, before launchd J 106 at 44.007..; mount: /dev/ufsroot0 on / (apfs, local, journaled, noatime), MKB_INIT 0x1480d000 = rstr03k; no exec fstypeovr; fileproviderd pid 244 since boot, never restarted; Files opened at On My iPhone: LocalStorage provider loaded, J 74 answered 0 zeroed, no VFSItem errors (only iCloud clouddocs errors, no Apple ID); Settings > iPhone Storage: StorageData sizes computed (APFSIOC ENOTTY as before). Smoke rtr-0009 627 s: panic 0 (LASTLOG panic record is rgpu16a, older), CRASH assistantd 52 + driverkitd 4 (baseline loops both), Wi-Fi joined 68 s, cell data pdp_ip0 99.7 s (= baseline), sensors 6/6, BT, GNSS, GPU slumber/wake 295 ms. Retired (owner OK): /var/local/bin/fstypeovr, /var/local/lib/FPAPFS.dylib; launchd.plist without org.iosonpixel.fstypeovr. state apply --retire: no drift.
