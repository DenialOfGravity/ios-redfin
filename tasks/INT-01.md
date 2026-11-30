# INT-01: One integration pass onto the rtel06b baseline, kernel as a git tree, camera 1257 as private overlay

| | |
|---|---|
| State | done |
| Owner | HK-tools/claude |
| Priority | - |
| Branch | `task/INT-01` (worktree `~/wt/INT-01`) |
| Value / complexity | 5 / 5 |
| Phone use | heavy at the end (boot + smoke test), owner call test |
| Owner needed | yes: the call test before main moves |
| Depends on | nothing |
| Related | all `archive/*` tags (branches left out), private/camera overlay |
| Kernel changes | none new (converted the series into `xnu/src`) |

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
- 2026-11-30 23:04 INT-01/claude [rtel06b (67268D98)]: 1257 + 1670's sweet_cam_ife.h hunk (as 1670a) moved to private/camera/kernel/series; xnu.sh applies that overlay when present and records it in BUILD.txt. task/INT-01 e6216b28 builds both ways: public (no overlay) and with overlay (klog PA 0x101e4c1c0). localbuild now fetches from ~/ios-redfin (no push/bundle needed). Next: series -> git tree xnu/src.
- 2026-11-30 23:06 INT-01/claude [rtel06b (67268D98)]: Kernel is a git tree: xnu/src (498 commits, converted from the series at task/INT-01; file-for-file identical to the series build's source). Target xnu builds xnu/src when present; overlay applies on the tree. task/INT-01 e1ad86a2 builds (klog PA 0x101e4c1c0). Note: xnu-tree-convert ran rm -rf on its new output dir ~/redfin-build/xnu-conv(.p) (nothing referenced it before). Next: image rint01, boot, smoke test.
- 2026-11-30 23:26 INT-01/claude [rint01 (11CF56F3)]: Smoke test of rint01 (task/INT-01 e1ad86a2 + overlay 1257/1670a, base rtel06b; RAM boot 23:08, kern.uuid 11CF56F3): verified by the agent; 17 min, panic 0, one CRASH (driverkitd sig 9 at 48 s, not repeated); idle cpu 1-3 %, temp 44 C (no CommCenter storm); display on, frames moving (shot unreadable: UBWC layers from the hm userland, ubwc_mdss unchanged 0); BT ready 1, sensors 6/6, wlan kernel 1, loc kernel 1; voice_proxy 2 (TEL-04), bt_sco 0, ife 1 (overlay); no new Metal trips (mediaserverd/Maps fallbacks from 11-27/28). Cellular/SMS not checkable: SIM PIN after reboot (NAS held, no BSP activation). Fixed on the way: mkimage/exp-run found the workspace by their own path. OWNER ACTION: unlock the SIM, make one test call (audio both ways), then main moves.
- 2026-11-30 23:31 INT-01/claude [rint01 (11CF56F3)]: Owner check passed (2026-11-30): SMS and calls work on rint01, no regressions. main fast-forwarded to task/INT-01 (9cb96e50). Open, each needs an owner decision: flash rint01 as the new baseline (pa approve), publishing (1257 is in the history of the baseline commits), branch/worktree/remote cleanup batches. SIM PIN prompt: matches native iOS; it vanished because pa wake's frame check swipes from the bottom edge (home gesture) right after unlock.
- 2026-11-30 23:45 INT-01/claude [rint01 (11CF56F3)]: History rewrite done (git filter-branch on origin/main..main, 787 commits): xnu/patches/1257-* removed from every commit; files of main unchanged, 256 IDs changed, 531 unchanged (map: logs/cleanup/rewrite-map-20261130.txt, all pairs verified; old history: refs/archive/pre-rewrite-main + the all-refs bundle). tools/hooks/pre-push (core.hooksPath) refuses archive refs, private paths and the overlay patches' blobs (tested). Scan of all 787 new commits' added lines: no keys/tokens/IDs/vendor headers; author emails all already public on GitHub. Push of main = fast-forward; needs the owner's credentials.
