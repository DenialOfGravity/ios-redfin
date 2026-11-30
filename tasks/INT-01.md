# INT-01: One integration pass onto the rtel06b baseline, kernel as a git tree, camera 1257 as private overlay

| | |
|---|---|
| State | doing |
| Owner | HK-tools/claude |
| Branch | `task/INT-01` (worktree `~/wt/INT-01`) |
| Value / complexity | 5 / 5 |
| Phone use | heavy at the end (boot + smoke test), owner call test |
| Owner needed | yes: the call test before main moves |
| Depends on | nothing |
| Related | all `archive/*` tags (branches left out), private/camera overlay |
| Kernel patch numbers | none new |

## Goal (owner decisions 2026-11-30)

- Base: `0599d53e` (wq/TEL-06b, the rtel06b kernel, flashed to boot_a) + main's tools/tracker/learnings.
- Merge: `privr-pm`, `int-1129-u`, `wq/TEL-04`, `wq/PWR-02`, `wq/SYS-03`, `wq/LOC-02`, `ui90`. Everything else unmerged is
  tagged `archive/<name>`; `ws-cam-icp` belongs in the private camera overlay.
- Conflicts: resolve, keep both behaviours where possible, note each below.
- Patch 1257 (camera IFE pixel path, vendor-derived) leaves the public series; the build applies
  `private/camera/kernel/*.patch` when that folder exists, and images record whether it did.
- The patch series (1267-1680) becomes commits on the XNU tree, merged into main as `xnu/src`; `xnu/patches` is frozen.
- Check before main moves: agent smoke test (verified kernel, 15 min no panic/CRASH, display/touch, Wi-Fi, cellular,
  SMS, BT, sensors, temps, no new Metal trips) + the owner's call test. Push to GitHub only after that + a final scan.

## Result log
- 2026-11-30 23:00 INT-01/claude [rtel06b (67268D98)]: main + the 7 approved branches merged on task/INT-01 (61342629, 152 commits past 0599d53e). Conflicts resolved: tools/agent lastlog/netlog-rx/wake-top -> main's supersets; NOTES.md both blocks; camera_device.c -> int-1129-u Video-60 4224x2376 (MED-01); xtrafetch plist -> int-1129-u RunAtLoad/KeepAlive. 75 archive/* tags. Next: 1257 out to the private overlay, build.
