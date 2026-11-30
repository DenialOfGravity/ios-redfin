# LOC-02: GNSS: XTRA assistance auto-refresh

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/LOC-02` (worktree `~/wt/LOC-02`) |
| Priority | tier 1 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 2/5 |
| Estimate | 1 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | LOC-01 |
| Kernel changes | commits on `task/LOC-02` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-status-2026-11-19-gnss.md (Versions: xtra3.bin; INJECT_XTRA_DATA status 3 for a stale file)
- ctx sysctl loc

## Where it stands (2026-11-26; verify on the phone before relying on it)
XTRA (predicted orbits) is injected by the kernel bridge (1307) from /var/local/xtra/xtra3.bin, a file copied by hand from Stock/xtra; valid 168 h; refused when stale. No auto-download.

## Goal
The phone keeps a fresh XTRA file without the PC: a small userland job downloads it about daily over Wi-Fi or cell (tiny file) and asks the kernel to re-inject (kern.sweet_loc_reload).

## Steps
1. Get the XTRA server names from public sources / the stock gps.conf (PF/Stock, read-only).
2. Write a tiny launchd job (our daemon or a script run by an existing sweet tool) with backoff; prefer Wi-Fi; never in git: the downloaded file.
3. Check the injection result status in kern.sweet_loc_stats after a reload.

## Done when
Fresh file downloaded and injected (status ok) without the PC.

## Result log

- 2026-11-28 13:59 migration: the report below moved here from agent/briefs/2026-11-26/results/LOC-02.md

### Report


- **Outcome**: done — `xtrafetch` downloads fresh `xtra3Mgrbeji.bin` directly on-device (Wi-Fi preferred, cellular fallback after 72 h, exponential backoff) and triggers `kern.sweet_loc_reload=1`; kernel bridge (1307) injected it with `status 0` (`xinj 1`), and GNSS immediately locked onto 7–8 SVs for its first 3D fix (`hunc 51 m`, `vunc 13 m`).

#### Changes
- **Branch**: `wq/LOC-02` (local only, base `78d36c3391` / `rdef1127`), commit `d064b5e4`
- **Bundle**: `PF/agent/stage/wq-LOC-02.bundle` (9.9 MB)
- **Kernel patches / sysctls**: none (uses existing `kern.sweet_loc_reload` from patch `1307`)
- **Files added/changed**:
  - `phone/tools/xtrafetch.m` — Objective-C (`NSURLSession`) downloader rotating `https://path{1,2,3}.xtracloud.net/xtra3Mgrbeji.bin`, atomic write to `/var/local/xtra/xtra3.bin` (never in git), `kern.sweet_loc_reload=1`, one-shot + `--daemon` mode (`24 h` refresh, `72 h` cell fallback, `60 s`–`4 h` backoff).
  - `phone/boot/org.iosonpixel.xtrafetch.plist` — `launchd` job (`org.iosonpixel.xtrafetch`, `KeepAlive PathState /var/local/loc.on`, logs to `/var/local/xtrafetch.log`).
  - `phone/tools/build.sh` — added `xtrafetch` to Foundation tool builds.
- **Phone files**:
  - `/var/local/bin/xtrafetch` (`mode 755`, sha256 `cc54edbd0e5d4f1d8fcf2b1bfa710f317d6ee274e48c9abeb2a95237e0844987`, installed via `pa put`)
  - `/var/local/xtra/xtra3.bin` (`63,486 B`, `2026-11-28 13:55`, downloaded directly on-device)

#### Verification
- Server reachability from phone:
  - `nettest path{1,2,3}.xtracloud.net https://path{1,2,3}.xtracloud.net/xtra3Mgrbeji.bin` → all 3 returned `HTTP 200, 63486 bytes` (`362–440 ms`).
- On-device fetch + skip check:
  - `/var/local/bin/xtrafetch` → `saved 63486 bytes from https://path1.xtracloud.net/xtra3Mgrbeji.bin (cell=0) -> /var/local/xtra/xtra3.bin` + `poked kern.sweet_loc_reload=1` (`rc=0`).
  - Second run → `fresh (0 s old < 86400 s), skipping` (`rc=0`).
- Kernel injection & fix (`pa klog --grep "SWEET LOC"`, `sctl kern.sweet_loc_stats`):
  - `[90664.074] SWEET LOC: XTRA injected: 63486 bytes in 62 parts with 0x00a7 in 188 ms; cmask 0x1b`
  - `kern.sweet_loc_stats`: `xtra done | ... xinj 1 drop 0 qdrop 0`
  - Bonus (`LOC-01`): `[90750.840] fix #88 status 0 hunc 74 m vunc 17 m svs used 7 ttff 86.9 s tech 0x1 utc yes (FIRST GOOD FIX)`, converging to `hunc 51 m / vunc 13 m` (`7–8 SVs`).

#### Leftovers on the phone
- Temp override: `file:/var/local/bin/xtrafetch` (kept installed for coordinator promotion; revertable with `pa revert file:/var/local/bin/xtrafetch`).
- `/var/local/xtra/xtra3.bin` refreshed in place (not in git).

#### Open issues / Next steps
- **Promotion**: merge `phone/boot/org.iosonpixel.xtrafetch.plist` into `/System/Library/xpc/launchd.plist` via `tools/launchd-add-job.py` and promote `/var/local/bin/xtrafetch` into `state/redfin.toml` when integrating `wq/LOC-02`.
- **NEEDS GEMINI**: none (note: Maps tripped `hakios-metal` → `SweetMetal2` fallback during the location test).
- **OWNER ACTION**: none.
